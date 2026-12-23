#include "ProcessCoordinator.h"
#include "RuntimeFixture.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/RecordReferences.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "core/MetadataBlob.h"
#include "core/ScanReadWitness.h"
#include "db/Database.h"
#include "scanner/TagReader.h"
#include "scanner/RatingFilePublication.h"
#include "native/EventLoop.h"
#include "scanner/CoreScanStore.h"
#include "scanner/ScanDelivery.h"
#include "scanner/ScanPipeline.h"
#include "runtime/LibraryReader.h"
#include "runtime/LibraryWriter.h"
#include "runtime/QueueSession.h"
#include "runtime/RatingSyncService.h"
#include "scanner/ArtworkCache.h"
#include "app/AppPaths.h"
#include "app/RadioPreparation.h"
#include "features/FeatureStoreLock.h"

#include <QLockFile>
#include <QUrl>

#include "scanner/CoreRatingMirror.h"
#include "scanner/FileTagCapture.h"
#include "domain/AudioVerifyLoader.h"
#include "domain/binding/FileContentProof.h"
#include "domain/binding/LocalBindingRestore.h"

#include <QBuffer>
#include <QCoreApplication>
#include <QEventLoop>
#include <QElapsedTimer>
#include <QCryptographicHash>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QFile>
#include <QProcess>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <png.h>
#include <sqlite3.h>
#include <taglib/fileref.h>
#include <taglib/flacfile.h>
#include <taglib/flacpicture.h>
#include <taglib/tpropertymap.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <dirent.h>
#include <dlfcn.h>
#include <fstream>
#include <fcntl.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#include <iostream>
#include <semaphore>
#include <sstream>
#include <stdexcept>

#ifdef __GLIBC__
#include <malloc.h>
#endif

namespace d = muzaiten::domain;
namespace m = muzaiten::musicdata;
namespace rt = muzaiten::runtime;
using namespace std::chrono_literals;
using namespace Qt::StringLiterals;
using Clock = std::chrono::steady_clock;

std::atomic_bool g_stripStatxMountIds{false};
std::atomic<std::uint64_t> g_failFsyncDev{0};
std::atomic<std::uint64_t> g_failFsyncInode{0};

extern "C" int fsync(int fd)
{
    using FsyncFn = int (*)(int);
    static const auto realFsync = reinterpret_cast<FsyncFn>(dlsym(RTLD_NEXT, "fsync"));
    const auto failIno = g_failFsyncInode.load(std::memory_order_relaxed);
    if (failIno != 0) {
        struct stat st {};
        if (fstat(fd, &st) == 0
            && static_cast<std::uint64_t>(st.st_ino) == failIno
            && static_cast<std::uint64_t>(st.st_dev) == g_failFsyncDev.load(std::memory_order_relaxed)) {
            errno = EIO;
            return -1;
        }
    }
    return realFsync(fd);
}

extern "C" int statx(int dirfd, const char *__restrict path, int flags,
    unsigned int mask, struct statx *__restrict buf) noexcept
{
    using StatxFn = int (*)(int, const char *, int, unsigned int, struct statx *);
    static const auto realStatx = reinterpret_cast<StatxFn>(dlsym(RTLD_NEXT, "statx"));
    const int rc = realStatx(dirfd, path, flags, mask, buf);
    if (rc == 0 && g_stripStatxMountIds.load(std::memory_order_relaxed)) {
#ifdef STATX_MNT_ID
        buf->stx_mask &= ~STATX_MNT_ID;
#endif
#ifdef STATX_MNT_ID_UNIQUE
        buf->stx_mask &= ~STATX_MNT_ID_UNIQUE;
#endif
        buf->stx_mnt_id = 0;
    }
    return rc;
}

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
    require(reply->has_value(), "Timed out waiting for a production caller reply");
    return std::move(**reply);
}

template<class Outcome>
d::CoreResult<Outcome> submit(d::DomainCoordinator &owner, auto command)
{
    return await<d::CoreResult<Outcome>>([&](auto reply) {
        take(owner.submit({}, std::move(command), std::move(reply)));
    });
}

std::string id(std::string_view kind) { return m::TypeId::mint(kind).format(); }

std::string rawToHex(std::string_view raw)
{
    return QByteArray(raw.data(), static_cast<qsizetype>(raw.size())).toHex().toStdString();
}

std::vector<std::string> tagValues(const std::map<std::string, std::vector<std::string>> &tags, const std::string &key)
{
    const auto it = tags.find(key);
    return it == tags.end() ? std::vector<std::string>{} : it->second;
}

using Members = std::initializer_list<std::pair<std::string_view, m::Value>>;
m::Value object(Members fields)
{
    m::Value body{m::Value::Map{}};
    for (const auto &[key, value] : fields)
        m::setMember(body, key, m::decodeRecord(m::encodeRecord(value)));
    return body;
}

m::Value text(std::string_view value) { return m::stringValue(value); }
m::Value number(std::uint64_t value) { return {value}; }

d::CatalogueItem record(m::RecordKind kind, const std::string &identity, Members fields = {})
{
    auto body = object(fields);
    m::setMember(body, "id", text(identity));
    return {kind, m::encodeRecord(body)};
}

d::CatalogueItem link(const std::string &identity, const std::string &origin, const std::string &from,
    std::string_view relation, const std::string &to, std::string_view state = "accepted",
    std::string_view supersedes = {})
{
    m::Value::Array parents;
    if (!supersedes.empty()) parents.push_back(text(supersedes));
    std::string_view left = from, right = to;
    if ((relation == "same-as" || relation == "same-listener") && left > right) std::swap(left, right);
    return record(m::RecordKind::Link, identity, {{"origin", text(origin)}, {"from", text(left)},
        {"relation", text(relation)}, {"to", text(right)}, {"state", text(state)}, {"at", number(1)},
        {"supersedes", {std::move(parents)}}});
}

d::CatalogueItem file(const std::string &identity)
{
    return record(m::RecordKind::File, identity, {{"locator", text("/synthetic/music/" + identity)}});
}

d::CatalogueItem listing(const std::string &identity, std::string_view service,
    std::string_view instance = {})
{
    if (!instance.empty())
        return record(m::RecordKind::Listing, identity, {{"service", text(service)}, {"key", text(identity)},
            {"scope", text("account")}, {"instance", text(instance)}});
    return record(m::RecordKind::Listing, identity, {{"service", text(service)}, {"key", text(identity)},
        {"scope", text("public")}});
}

d::CatalogueItem release(const std::string &identity, const std::string &track)
{
    auto tracks = object({{"id", text(track)}, {"position", number(1)}, {"title", text("Same Title")}});
    m::Value::Array trackRows;
    trackRows.push_back(std::move(tracks));
    auto medium = object({{"position", number(1)}, {"tracks", {std::move(trackRows)}}});
    m::Value::Array media;
    media.push_back(std::move(medium));
    return record(m::RecordKind::Release, identity, {{"title", text("Same Title")}, {"media", {std::move(media)}}});
}

d::AdmitCatalogue batch(std::vector<d::CatalogueItem> records)
{
    d::AdmitCatalogue value;
    value.carrier = m::Carrier::Mhm;
    value.records = std::move(records);
    return value;
}

d::CoreCommandOutcome write(d::DomainCoordinator &owner, std::string name, std::vector<d::CatalogueItem> records)
{
    return take(submit<d::CoreCommandOutcome>(owner, d::CoreCommand{
        std::move(name), batch(std::move(records)), {}}));
}

std::atomic_bool denyCoreCommit{false}, holdHistoryReceipt{false}, atHistoryReceipt{false};
std::atomic_uint64_t projections{0}, graphSeeds{0}, sourceLoads{0}, sourceWrites{0}, runtimeSql{0};
std::atomic_uint64_t placementWrites{0}, capturesWritten{0}, legacyScanWrites{0};
std::atomic_uint64_t bindingVmSteps{0}, bindingStatements{0};
std::binary_semaphore resumeReceipt{0};
std::atomic_bool dropCaptureAck{false}, denyBindingCommit{false}, dropBindingAck{false};
std::atomic_bool crashRatingBeforeCommit{false}, dropRatingAck{false}, measureRatingSql{false};
std::mutex placementHookMutex;
std::function<void()> onPlacementRootSelect;
std::function<void()> onPlacementRowWrite;
std::function<void()> onRatingSettlementSelect;
std::function<void()> onRatingSettlementUpdate;
int placementRootSelectSkip = 0;
int placementRowWriteSkip = 0;
int ratingSettlementSelectSkip = 0;
int ratingSettlementUpdateSkip = 0;

std::atomic_uint64_t bindingRuns = 0;
thread_local bool measuringRuntime = false, projectedForFault = false, captureInTransaction = false, bindingInTransaction = false;
std::atomic_uint64_t ratingSql{0};
thread_local bool ratingInTransaction = false;
thread_local bool journalInTransaction = false, settlingInTransaction = false;
thread_local bool retirementInTransaction = false, stampInTransaction = false;
bool checkPublicationStamps = false;
enum class PublicationFault { None, Prepared, Published, Acknowledged, Retiring };
std::atomic<PublicationFault> publicationFault = PublicationFault::None;

int instrument(sqlite3 *db, char **, const sqlite3_api_routines *)
{
    const auto *filename = sqlite3_db_filename(db, "main");
    const std::string_view name(filename ? filename : "");
    if (name.ends_with("/core.sqlite") && sqlite3_db_readonly(db, "main") == 0) {
        const auto status = sqlite3_set_authorizer(db,
            [](void *, int action, const char *operation, const char *, const char *, const char *) {
                if (action == SQLITE_TRANSACTION && std::string_view(operation) == "BEGIN")
                    projectedForFault = false;
                if (action == SQLITE_TRANSACTION && std::string_view(operation) == "COMMIT"
                    && ((projectedForFault && denyCoreCommit.exchange(false))
                        || (bindingInTransaction && denyBindingCommit.exchange(false)))) return SQLITE_DENY;
                if (action == SQLITE_TRANSACTION && std::string_view(operation) == "COMMIT"
                    && ratingInTransaction && crashRatingBeforeCommit) {
                    std::cout << "Rating intents inserted before commit" << std::endl;
                    std::raise(SIGKILL);
                }
                return SQLITE_OK;
            }, nullptr);
        if (status != SQLITE_OK) return status;
    }
    return sqlite3_trace_v2(db, SQLITE_TRACE_STMT | SQLITE_TRACE_PROFILE, [](unsigned event, void *, void *statement, void *) {
        if (measuringRuntime) ++runtimeSql;
        if (event == SQLITE_TRACE_STMT && measureRatingSql) ++ratingSql;
        const auto *statementSql = sqlite3_sql(static_cast<sqlite3_stmt *>(statement));
        const std::string_view sql(statementSql ? statementSql : "");
        if (event == SQLITE_TRACE_PROFILE) {
            if (sql.find("ops_binding_") != std::string_view::npos) {
                ++bindingStatements;
                bindingVmSteps += static_cast<std::uint64_t>(
                    sqlite3_stmt_status(static_cast<sqlite3_stmt *>(statement), SQLITE_STMTSTATUS_VM_STEP, 1));
            }
            if (bindingInTransaction && sql == "COMMIT" && dropBindingAck) {
                std::cout << "Binding committed before acknowledgement" << std::endl;
                std::raise(SIGKILL);
            }
            if (captureInTransaction && sql == "COMMIT" && dropCaptureAck) {
                std::cout << "Capture committed before acknowledgement" << std::endl;
                std::raise(SIGKILL);
            }
            if (checkPublicationStamps && sql == "COMMIT"
                && (journalInTransaction || settlingInTransaction || retirementInTransaction))
                std::cout << "publication stamp " << (journalInTransaction ? "journal"
                    : settlingInTransaction ? "settlement" : "retirement") << ' ' << stampInTransaction << std::endl;
            if (sql == "COMMIT" && ((journalInTransaction && publicationFault == PublicationFault::Prepared)
                || (settlingInTransaction && publicationFault == PublicationFault::Acknowledged))) {
                std::cout << (journalInTransaction ? "Prepared journal committed" : "Verified publication committed") << std::endl;
                std::raise(SIGKILL);
            }
            if (ratingInTransaction && sql == "COMMIT" && dropRatingAck) {
                std::cout << "Rating intents committed before acknowledgement" << std::endl;
                std::raise(SIGKILL);
            }
            return 0;
        }
        if (sql.starts_with("BEGIN")) {
            captureInTransaction = false;
            bindingInTransaction = false;
            ratingInTransaction = false;
            journalInTransaction = false;
            settlingInTransaction = false;
            retirementInTransaction = false;
            stampInTransaction = false;
        }
        if (sql.starts_with("INSERT INTO ops_stamp")) stampInTransaction = true;
        if (sql.starts_with("INSERT INTO ops_rating_publication")) journalInTransaction = true;
        if (sql.starts_with("UPDATE ops_rating_publication SET settled=1")) {
            settlingInTransaction = true;
            if (sqlite3_db_readonly(sqlite3_db_handle(static_cast<sqlite3_stmt *>(statement)), "main") == 0) {
                std::function<void()> hook;
                {
                    std::lock_guard lock(placementHookMutex);
                    if (onRatingSettlementUpdate) {
                        if (ratingSettlementUpdateSkip > 0) --ratingSettlementUpdateSkip;
                        else hook = std::exchange(onRatingSettlementUpdate, {});
                    }
                }
                if (hook) hook();
            }
        }
        if (sql.starts_with("SELECT i.disposition,i.attempt,p.attempt,p.settled,i.file_rid")
            && sqlite3_db_readonly(sqlite3_db_handle(static_cast<sqlite3_stmt *>(statement)), "main") == 0) {
            std::function<void()> hook;
            {
                std::lock_guard lock(placementHookMutex);
                if (onRatingSettlementSelect) {
                    if (ratingSettlementSelectSkip > 0) --ratingSettlementSelectSkip;
                    else hook = std::exchange(onRatingSettlementSelect, {});
                }
            }
            if (hook) hook();
        }
        if (sql.starts_with("UPDATE ops_rating_publication SET manifest=")) {
            retirementInTransaction = true;
            if (publicationFault == PublicationFault::Retiring) {
                std::cout << "Recovery original retired before retirement acknowledgement" << std::endl;
                std::raise(SIGKILL);
            }
        }
        if (sql.starts_with("UPDATE ops_rating_intent SET delivered_native") && publicationFault == PublicationFault::Published) {
            std::cout << "File verified before durable completion" << std::endl;
            std::raise(SIGKILL);
        }
        if (sql.starts_with("INSERT INTO ops_binding_revision")) bindingInTransaction = true;
        if (sql.starts_with("SELECT 1 FROM ops_binding_policy")
            && sqlite3_db_readonly(sqlite3_db_handle(static_cast<sqlite3_stmt *>(statement)), "main") == 0)
            ++bindingRuns;
        if ((sql.starts_with("CREATE TABLE ops_binding_installation")
            || sql.starts_with("CREATE TABLE ops_rating_act")) && denyCoreCommit)
            projectedForFault = true;
        if (sql.starts_with("INSERT INTO ops_rating_intent")) {
            ratingInTransaction = true;
            if (denyCoreCommit) projectedForFault = true;
        }
        if (sql.starts_with("SELECT r.absolute_path FROM ops_file_root r JOIN core_meta")
            && sqlite3_db_readonly(sqlite3_db_handle(static_cast<sqlite3_stmt *>(statement)), "main") == 0) {
            std::function<void()> hook;
            {
                std::lock_guard lock(placementHookMutex);
                if (onPlacementRootSelect) {
                    if (placementRootSelectSkip > 0) --placementRootSelectSkip;
                    else hook = std::exchange(onPlacementRootSelect, {});
                }
            }
            if (hook) hook();
        }
        if (sql.starts_with("INSERT INTO ops_file_placement") || sql.starts_with("UPDATE ops_file_placement")) {
            ++placementWrites;
            std::function<void()> hook;
            {
                std::lock_guard lock(placementHookMutex);
                if (onPlacementRowWrite) {
                    if (placementRowWriteSkip > 0) --placementRowWriteSkip;
                    else hook = std::exchange(onPlacementRowWrite, {});
                }
            }
            if (hook) hook();
        }
        if (sql.starts_with("INSERT INTO ops_file_capture") || sql.starts_with("UPDATE ops_file_capture")) {
            ++capturesWritten;
            captureInTransaction = true;
            if (denyCoreCommit) projectedForFault = true;
        }
        if (sql.starts_with("UPDATE tracks SET missing") || sql.starts_with("UPDATE scan_roots SET last_scanned_at")
            || sql.starts_with("INSERT INTO tracks("))
            ++legacyScanWrites;
        if (sql.starts_with("SELECT k,from_rid,to_rid,to_term,state")
            && sql.find("WHERE to_rid") != std::string_view::npos) {
            ++projections;
        }
        if (sql.starts_with("SELECT DISTINCT to_term FROM link_key")) ++graphSeeds;
        if (sql == "SELECT canonical,body FROM ops_source_group") ++sourceLoads;
        if (sql.starts_with("INSERT INTO ops_source_group") || sql.starts_with("DELETE FROM ops_source_group")) {
            ++sourceWrites;
            if (denyCoreCommit) projectedForFault = true;
        }
        if (sql.starts_with("INSERT INTO ops_pair_receipt") && holdHistoryReceipt.exchange(false)) {
            atHistoryReceipt = true;
            resumeReceipt.acquire();
        }
        return 0;
    }, nullptr);
}

muzaiten::test::ProcessCoordinator open(const d::HistoryPath &path, d::DomainOpen mode)
{
    muzaiten::test::ProcessCoordinator owner;
    take(await<d::CoreResult<void>>([&](auto reply) {
        owner = muzaiten::test::makeProcessCoordinator(path, mode, std::move(reply));
        require(!owner->sourceIndex(), "Owner exposed a source snapshot before readiness");
    }));
    require(owner->sourceIndex() != nullptr, "Owner was ready without a source snapshot");
    return owner;
}

void compare(d::DomainCoordinator &owner, const std::string &recording)
{
    const auto snapshot = owner.sourceIndex();
    take(await<d::CoreResult<d::PairedCut>>([&](auto reply) {
        take(owner.readPair({}, [snapshot, recording](const auto &stores, const auto &) -> d::CoreResult<void> {
            const auto expected = stores.core.recordingSources(recording);
            if (!expected) return std::unexpected(expected.error());
            std::vector<d::RecordingSource> actual;
            const auto entry = snapshot->find(recording);
            if (entry)
                for (const auto &source : entry->sources) actual.push_back(source.accepted);
            const auto refused = [](std::string reason) -> d::CoreResult<void> {
                return std::unexpected(d::CoreError{d::CoreErrorCode::Rejected,
                    std::move(reason)});
            };
            if (actual != *expected) return refused("Published sources or witnesses differ from the typed Core view");
            if (!entry) return {};
            const auto alias = stores.core.canonical(d::AliasRelation::SameAs, recording);
            if (!alias) return std::unexpected(alias.error());
            if (entry->members != alias->members || entry->canonical != alias->canonical)
                return refused("Published source membership differs from the typed Core view");
            for (const auto &source : entry->sources) {
                const auto held = stores.core.find(source.accepted.id);
                if (!held) return std::unexpected(held.error());
                if (!*held) return refused("Published source has no holding");
                const auto body = m::decodeRecord((*held)->body);
                if (const auto *local = std::get_if<d::LocalSourceAddress>(&source.address)) {
                    if (local->locator != m::textMember(body, "locator"))
                        return refused("Published locator differs from its holding");
                } else {
                    const auto &listing = std::get<d::ListingSourceAddress>(source.address);
                    const auto *instance = m::get<std::string>(m::member(body, "instance"));
                    if (listing.service != m::textMember(body, "service") || listing.key != m::textMember(body, "key")
                        || listing.accountScoped != (m::textMember(body, "scope") == "account")
                        || listing.instance != (instance ? std::optional(*instance) : std::nullopt))
                        return refused("Published listing address differs from its holding");
                }
            }
            return {};
        }, std::move(reply)));
    }));
}

void verifyReopen(muzaiten::test::ProcessCoordinator &owner, const d::HistoryPath &path,
    std::initializer_list<std::string> recordings)
{
    const auto old = owner->sourceIndex();
    owner.reset();
    projections = graphSeeds = sourceLoads = sourceWrites = 0;
    owner = open(path, d::DomainOpen::ExistingPair);
    require(projections == 0 && graphSeeds == 0 && sourceLoads <= 1 && sourceWrites == 0,
        "Ordinary coordinator reopen rebuilt the source graph");
    for (const auto &recording : recordings) {
        const auto before = old->find(recording);
        const auto after = owner->sourceIndex()->find(recording);
        require(bool(before) == bool(after) && (!before || *before == *after),
            "Restart changed committed source membership, addresses or witnesses");
        compare(*owner, recording);
    }
}

bool contains(const d::SourceIndex &index, const std::string &recording, const std::string &source)
{
    const auto found = index.find(recording);
    return found && std::ranges::any_of(found->sources, [&](const auto &row) { return row.accepted.id == source; });
}

std::size_t allocated()
{
#ifdef __GLIBC__
    const auto heap = mallinfo2();
    return heap.uordblks + heap.hblkhd;
#else
    return 0;
#endif
}

std::size_t resident()
{
    std::ifstream rollup("/proc/self/smaps_rollup");
    for (std::string line; std::getline(rollup, line);)
        if (line.starts_with("Rss:")) return std::stoul(line.substr(4)) * 1024;
    return 0;
}

double ms(Clock::duration elapsed)
{
    return std::chrono::duration<double, std::milli>(elapsed).count();
}

struct Example {
    std::string recording = id("recording"), alias = id("recording"), noMatch = id("recording");
    std::string edition = id("release"), otherEdition = id("release");
    std::string track = id("track"), otherTrack = id("track");
    std::string local = id("file"), otherLocal = id("file");
    std::string original = id("listing"), privateListing = id("listing"), otherService = id("listing");
    std::string unproved = id("listing"), candidate = id("listing"), denied = id("listing");
    std::string conflict = id("listing");
    std::string originalLink = id("link");
    std::string privateLink = id("link"), sameAs = id("link");

    std::vector<d::CatalogueItem> records(const std::string &origin) const
    {
        using enum m::RecordKind;
        return {record(Recording, recording, {{"title", text("Same Title")}}), record(Recording, alias),
            record(Recording, noMatch), release(edition, track), release(otherEdition, otherTrack),
            file(local), file(otherLocal), listing(original, "alpha"), listing(privateListing, "alpha", "account-one"),
            listing(otherService, "beta"), listing(unproved, "alpha", "account-one"), listing(candidate, "beta"),
            listing(denied, "beta"), listing(conflict, "beta"),
            link(id("link"), origin, track, "plays-recording", recording),
            link(id("link"), origin, otherTrack, "plays-recording", recording),
            link(id("link"), origin, local, "file-of", track),
            link(id("link"), origin, otherLocal, "file-of", otherTrack),
            link(originalLink, origin, original, "listing-of", track),
            link(privateLink, origin, privateListing, "listing-of", alias),
            link(id("link"), origin, otherService, "listing-of", recording),
            link(id("link"), origin, candidate, "listing-of", recording, "candidate"),
            link(id("link"), origin, denied, "listing-of", recording, "rejected"),
            link(id("link"), origin, conflict, "listing-of", recording),
            link(id("link"), origin, conflict, "listing-of", recording, "rejected"),
            link(sameAs, origin, alias, "same-as", recording)};
    }
};

rt::ListingRoute route(std::string connection, std::string service,
    std::optional<std::string> accountInstance = {})
{
    return {std::move(connection), std::move(service), accountInstance.has_value(), std::move(accountInstance)};
}

void allow(rt::SourceAvailability &available, const std::string &listingId, rt::ListingRoute eligible)
{
    auto &entry = available.listings[listingId];
    entry.bound.emplace(eligible.connection, eligible);
    entry.preferred = std::move(eligible);
}

void populate(d::DomainCoordinator &owner, const std::string &origin, const std::string &wideRecording,
    unsigned unrelated, const std::vector<std::string> &wideListings, rt::SourceAvailability &availability)
{
    using enum m::RecordKind;
    const auto alternatives = static_cast<unsigned>(wideListings.size());
    const auto started = Clock::now();
    write(owner, "wide-root", {record(Recording, wideRecording)});
    for (unsigned base = 0; base < unrelated + alternatives; base += 250) {
        std::vector<d::CatalogueItem> rows;
        for (unsigned n = base; n < std::min(base + 250, unrelated + alternatives); ++n) {
            if (n < unrelated) {
                // A bounded library mixture of a held release track, its local
                // file, and periodic public catalogue alternatives.
                const auto r = id("recording"), t = id("track"), f = id("file");
                rows.push_back(record(Recording, r));
                rows.push_back(release(id("release"), t));
                rows.push_back(file(f));
                availability.localFiles.insert(f);
                rows.push_back(link(id("link"), origin, t, "plays-recording", r));
                rows.push_back(link(id("link"), origin, f, "file-of", t));
                if (n % 4 == 0) {
                    const auto remote = id("listing");
                    rows.push_back(listing(remote, "beta"));
                    allow(availability, remote, route("conn-beta", "beta"));
                    rows.push_back(link(id("link"), origin, remote, "listing-of", t));
                }
            } else {
                const auto &remote = wideListings[n - unrelated];
                rows.push_back(listing(remote, "wide"));
                rows.push_back(link(id("link"), origin, remote, "listing-of", wideRecording));
            }
        }
        write(owner, "populate-" + std::to_string(base), std::move(rows));
    }
    std::cout << "population unrelated=" << unrelated << " alternatives=" << alternatives
              << " ms=" << ms(Clock::now() - started) << '\n';
}

const rt::SourceDecision &expect(const rt::SourceDecisions &window, std::size_t slot,
    rt::SourceReason reason, const std::string &actual, std::string_view connection = {})
{
    require(window[slot].has_value(), "Missing decision for an occurrence");
    const auto &decision = *window[slot];
    require(decision.reason == reason, "Unexpected source decision reason for slot " + std::to_string(slot));
    require((decision.actual ? decision.actual->accepted.id : "") == actual,
        "Unexpected accepted source in slot " + std::to_string(slot));
    require(decision.connection.value_or("") == connection, "Unexpected selected account");
    return decision;
}

struct Timings {
    rt::SourceDecisions decisions;
    double fresh, p50, p99, max;
    bool offFrontend;
};

Timings lookup(CoreClient &client, const rt::SourceWindow &window, const rt::SourceAvailability &availability,
    const rt::SourcePreferences &preferences, unsigned repeats = 1, bool manifestRoutes = false)
{
    const auto result = await<Async::Result<Timings>>([&](auto reply) {
        client.queryValue(client.aliveToken(), [=, caller = QThread::currentThread()](AppCore &core) {
            Timings sample{};
            sample.offFrontend = QThread::currentThread() != caller;
            std::vector<double> elapsed;
            elapsed.reserve(repeats);
            measuringRuntime = true;
            for (unsigned i = 0; i < repeats; ++i) {
                const auto before = Clock::now();
                sample.decisions = manifestRoutes ? core.playbackSources(window, preferences)
                    : core.playbackSources(window, availability, preferences);
                elapsed.push_back(ms(Clock::now() - before));
            }
            measuringRuntime = false;
            sample.fresh = elapsed.front();
            std::ranges::sort(elapsed);
            sample.p50 = elapsed[elapsed.size() / 2];
            sample.p99 = elapsed[elapsed.size() * 99 / 100];
            sample.max = elapsed.back();
            return sample;
        }, std::move(reply));
    });
    require(result.ok() && result.value->offFrontend, "Run the typed source decision on the runtime thread");
    if (const auto events = runtimeSql.load(); events != 0)
        throw std::runtime_error("Source decisions issued SQLite statements on the runtime thread ("
            + std::to_string(events) + " trace events)");
    return *result.value;
}

void runtimeChoices(const StoreGeneration &profile, const d::GenerationId &generation, const Example &e,
    const std::string &wide, const std::vector<std::string> &wideListings, rt::SourceAvailability available)
{
    RuntimeHost runtime(RuntimeHost::Mode::Threaded, [] { return new RuntimeTest::InertPlayback; });
    CoreClient caller(runtime);
    std::optional<bool> stopped;
    auto stopConn = runtime.stopped.connectScoped(caller.aliveToken(), [&](bool clean) { stopped = clean; });
    const auto close = qScopeGuard([&] {
        if (!stopped) {
            runtime.shutdown();
            (void)QTest::qWaitFor([&] { return stopped.has_value(); }, 8000);
        }
    });
    runtime.start(profile, generation);
    require(QTest::qWaitFor([&] { return caller.isReady(); }, 20000), "Threaded runtime did not become ready");

    using enum rt::SourceReason;
    const rt::OccurrenceSource bound{e.original, "conn-original", e.track};
    rt::SourceWindow window{rt::SourceOccurrence{"first", e.recording, bound, e.edition},
        rt::SourceOccurrence{"repeat", e.recording, rt::OccurrenceSource{e.privateListing, "conn-private", {}}, {}},
        rt::SourceOccurrence{"metadata-only", e.noMatch, rt::OccurrenceSource{e.unproved, "conn-private", {}}, {}}};
    allow(available, e.original, route("conn-original", "alpha"));
    allow(available, e.privateListing, route("conn-private", "alpha", "account-one"));
    allow(available, e.otherService, route("conn-beta", "beta"));
    allow(available, e.unproved, route("conn-private", "alpha", "account-one"));
    available.localFiles.insert(e.local);
    const rt::SourcePreferences normal{false, {{"beta", 0}, {"alpha", 1}}};

    // The window includes an accepted account listing so the manifest-backed
    // entry point must use the published owner snapshot on the runtime thread.
    const auto manifest = lookup(caller, window, {}, normal, 1, /*manifestRoutes=*/true);
    expect(manifest.decisions, 1, Unavailable, "");

    const auto first = lookup(caller, window, available, normal, 3000);
    const auto &boundResult = expect(first.decisions, 0, Original, e.original, "conn-original");
    require(boundResult.occurrence == "first" && boundResult.original == bound,
        "Playback decision did not preserve original occurrence coordinates");
    require(boundResult.actual->accepted.bindings[boundResult.binding].links == std::vector{e.originalLink},
        "Playback decision dropped the original binding's acceptance witness");
    expect(first.decisions, 1, Original, e.privateListing, "conn-private");
    expect(first.decisions, 2, Unavailable, "");

    auto withoutConnection = window;
    withoutConnection[0]->original->connection.reset();
    withoutConnection[1]->original->connection.reset();
    const auto preferredRoutes = lookup(caller, withoutConnection, available, normal).decisions;
    require(preferredRoutes[0] && preferredRoutes[0]->reason == Original,
        "An eligible original public listing lost priority when its occurrence carried no connection");
    const auto &publicResult = expect(preferredRoutes, 0, Original, e.original, "conn-original");
    require(publicResult.original == withoutConnection[0]->original,
        "Choosing a connection changed the occurrence's original binding");
    expect(preferredRoutes, 1, Original, e.privateListing, "conn-private");

    auto otherAccount = available;
    allow(otherAccount, e.privateListing, route("other-account", "alpha", "account-two"));
    expect(lookup(caller, withoutConnection, otherAccount, normal).decisions, 1, LocalAlternative, e.local);
    auto denied = route("ungranted", "alpha", "account-one");
    denied.accountMatched = false;
    allow(otherAccount, e.privateListing, std::move(denied));
    expect(lookup(caller, withoutConnection, otherAccount, normal).decisions, 1, LocalAlternative, e.local);

    auto preferLocal = normal;
    preferLocal.preferLocal = true;
    expect(lookup(caller, window, available, preferLocal).decisions, 0, PreferLocal, e.local);
    available.localFiles.erase(e.local);
    available.localFiles.insert(e.otherLocal);
    const auto pinned = lookup(caller, window, available, preferLocal).decisions;
    require(pinned[0] && pinned[0]->actual && pinned[0]->actual->accepted.id != e.otherLocal,
        "An edition pin admitted the local file from a different same-title release");
    expect(pinned, 0, Original, e.original, "conn-original");

    allow(available, e.original, route("other-public-account", "alpha"));
    available.listings[e.original].bound.erase("conn-original"); // Retired or otherwise ineligible.
    expect(lookup(caller, window, available, normal).decisions, 0, Unavailable, "");
    available.localFiles.insert(e.local);
    expect(lookup(caller, window, available, normal).decisions, 0, LocalAlternative, e.local);

    window[0]->pinnedRelease.reset();
    available.localFiles.erase(e.local);
    available.localFiles.erase(e.otherLocal);
    allow(available, e.privateListing, route("wrong-private-account", "alpha", "account-two"));
    available.listings[e.privateListing].bound.erase("conn-private");
    const auto fallback = lookup(caller, window, available, normal).decisions;
    expect(fallback, 0, ServiceAlternative, e.otherService, "conn-beta");
    expect(fallback, 1, ServiceAlternative, e.otherService, "conn-beta");
    const rt::SourcePreferences alphaFirst{false, {{"alpha", 0}, {"beta", 1}}};
    expect(lookup(caller, window, available, alphaFirst).decisions, 0,
        ServiceAlternative, e.otherService, "conn-beta");
    allow(available, e.privateListing, route("conn-private", "alpha", "account-one"));
    expect(lookup(caller, window, available, alphaFirst).decisions,
        0, ServiceAlternative, e.privateListing, "conn-private");

    rt::SourceWindow wideWindow;
    for (std::size_t slot = 0; slot < wideWindow.size(); ++slot)
        wideWindow[slot] = rt::SourceOccurrence{"wide-" + std::to_string(slot), wide, {}, {}};
    require(!wideListings.empty(), "Missing wide-candidate oracle");
    const auto &onlyAvailable = wideListings.back();
    allow(available, onlyAvailable, route("conn-wide", "wide"));
    const auto large = lookup(caller, wideWindow, available, normal, 3000);
    for (std::size_t slot = 0; slot < wideWindow.size(); ++slot)
        expect(large.decisions, slot, ServiceAlternative, onlyAvailable, "conn-wide");

    require(first.p99 < 2 && large.p99 < 2, "Runtime decision p99 exceeded the 2 ms target");
    const auto report = [](std::string_view name, const Timings &sample) {
        std::cout << "runtime " << name << " fresh/p50/p99/max milliseconds="
                  << sample.fresh << '/' << sample.p50 << '/' << sample.p99 << '/' << sample.max
                  << " SQL statements=" << runtimeSql << '\n';
    };
    report("ordinary", first);
    report("wide", large);
    runtime.shutdown();
    require(QTest::qWaitFor([&] { return stopped.has_value(); }, 8000) && *stopped, "Runtime failed to drain");
}

d::CrossStoreCommand mixed(const Example &example, const std::string &origin, d::CatalogueItem revision)
{
    using enum m::RecordKind;
    const auto history = id("history");
    const auto listener = id("listener");
    auto at = object({{"utc", number(1000)}, {"precision", text("millisecond")}, {"anchor", text("start")}});
    return {"mixed-source-retraction", {batch({std::move(revision)}), example.recording,
        {record(History, history, {{"listener", text(listener)}, {"kind", text("native")}}),
         record(Listen, id("listen"), {{"history", text(history)}, {"recording", text(example.recording)},
             {"witness", text("native-player")}, {"origin", text(origin)}, {"at", std::move(at)}})}}};
}

void commitBoundary(muzaiten::test::ProcessCoordinator &process, const d::HistoryPath &path,
    const Example &e, const std::string &origin)
{
    auto &owner = *process;
    const auto snapshot = owner.sourceIndex();
    const auto rejected = id("link");
    auto change = mixed(e, origin, link(rejected, origin, e.privateListing, "listing-of", e.alias,
        "retracted", e.privateLink));

    atHistoryReceipt = false;
    holdHistoryReceipt = true;
    bool receiptReleased = false;
    const auto unblock = qScopeGuard([&] {
        if (!receiptReleased) resumeReceipt.release();
    });
    auto lost = std::make_unique<muzaiten::native::AliveGuard>();
    bool callback = false;
    take(owner.submit(lost->token(), change, [&](auto) { callback = true; }));
    lost.reset();
    require(QTest::qWaitFor([&] { return atHistoryReceipt.load(); }, 8000),
        "History receipt never reached the post-Core-commit boundary");
    const auto postCommit = owner.sourceIndex();
    require(postCommit != snapshot && postCommit->revision() == snapshot->revision() + 1,
        "Mixed Core commit did not publish before the blocked History receipt");
    require(contains(*snapshot, e.recording, e.privateListing)
        && !contains(*postCommit, e.recording, e.privateListing)
        && !contains(*postCommit, e.alias, e.privateListing),
        "Retracted source survived publication, or a retained snapshot changed");
    require(postCommit->find(e.recording) == postCommit->find(e.alias),
        "One snapshot contains inconsistent entries for the same component");

    resumeReceipt.release();
    receiptReleased = true;
    const auto retry = take(submit<d::CrossStoreOutcome>(owner, change));
    require(retry.replayed && !callback && owner.sourceIndex() == postCommit,
        "Lost-reply replay did source work or returned a second result");
    compare(owner, e.recording);

    const auto recover = link(id("link"), origin, e.privateListing, "listing-of", e.alias, "accepted", rejected);
    denyCoreCommit = true;
    const auto refused = submit<d::CoreCommandOutcome>(owner, d::CoreCommand{"commit-denied", batch({recover}), {}});
    require(!refused && refused.error().code == d::CoreErrorCode::Storage && !denyCoreCommit,
        "Expected a failed SQLite COMMIT after preparing the source projection");
    require(owner.sourceIndex() == postCommit, "Rolled-back candidate escaped to runtime readers");
    compare(owner, e.alias);

    verifyReopen(process, path, {e.recording, e.alias});
    const auto recovered = write(*process, "commit-denied", {recover});
    require(recovered.changed && !recovered.replayed && contains(*process->sourceIndex(), e.alias, e.privateListing),
        "The refused transaction's ID or source state survived retry");
}

void aliasesAndTrust(muzaiten::test::ProcessCoordinator &owner, const d::HistoryPath &path,
    const Example &e, const std::string &origin)
{
    using enum m::RecordKind;
    const auto before = owner->sourceIndex();
    const auto split = id("link");
    write(*owner, "split", {link(split, origin, e.alias, "same-as", e.recording, "retracted", e.sameAs)});
    const auto separated = owner->sourceIndex();
    require(separated != before && separated->revision() == before->revision() + 1
        && contains(*before, e.recording, e.privateListing)
        && !contains(*separated, e.recording, e.privateListing)
        && contains(*separated, e.alias, e.privateListing),
        "Split failed to remove the other recording's source or changed the retained revision");
    verifyReopen(owner, path, {e.recording, e.alias});
    write(*owner, "rejoin", {link(id("link"), origin, e.alias, "same-as", e.recording, "accepted", split)});
    require(owner->sourceIndex()->find(e.alias) == owner->sourceIndex()->find(e.recording)
        && contains(*owner->sourceIndex(), e.recording, e.privateListing), "Merge did not restore the grouped index");
    verifyReopen(owner, path, {e.recording, e.alias});

    const auto aliasTrack = id("track"), added = id("listing"), otherRelease = id("release");
    const auto bridge = id("link");
    write(*owner, "track-alias", {release(otherRelease, aliasTrack), listing(added, "beta"),
        link(id("link"), origin, added, "listing-of", aliasTrack),
        link(bridge, origin, aliasTrack, "same-as", e.track)});
    auto trackVersion = owner->sourceIndex();
    require(contains(*trackVersion, e.recording, added), "Track alias did not bring its source into the group");
    compare(*owner, e.recording);
    write(*owner, "track-split", {link(id("link"), origin, aliasTrack, "same-as", e.track, "retracted", bridge)});
    require(contains(*trackVersion, e.recording, added) && !contains(*owner->sourceIndex(), e.recording, added),
        "Track alias split did not invalidate play paths");

    const auto trusted = owner->sourceIndex();
    const auto trust = [&](std::string name, d::UserTrust decision) {
        take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{
            std::move(name), d::SetOriginTrust{origin, decision}, {}}));
    };
    trust("revoke", d::UserTrust::Revoke);
    require(!owner->sourceIndex()->find(e.recording) && trusted->find(e.recording),
        "Trust revocation still exposes sources from that origin");
    verifyReopen(owner, path, {e.recording, e.alias});
    trust("grant-again", d::UserTrust::Grant);
    require(contains(*owner->sourceIndex(), e.recording, e.privateListing), "Trust grant failed to restore sources");
    verifyReopen(owner, path, {e.recording, e.alias});

    const auto wideRoot = id("recording"), wideFile = id("file");
    std::vector<d::CatalogueItem> rows{record(Recording, wideRoot), file(wideFile),
        link(id("link"), origin, wideFile, "file-of", wideRoot)};
    std::vector<std::string> members;
    for (unsigned i = 0; i < 127; ++i) {
        auto member = id("recording");
        rows.push_back(record(Recording, member));
        rows.push_back(link(id("link"), origin, member, "same-as", wideRoot));
        members.push_back(std::move(member));
    }
    write(*owner, "wide-alias-component", std::move(rows));
    const auto group = owner->sourceIndex()->find(wideRoot);
    require(group && std::ranges::all_of(members, [&](const auto &member) {
        return owner->sourceIndex()->find(member) == group;
    }), "Wide component does not share one projected recording");
    verifyReopen(owner, path, {wideRoot, members.back()});
}

void listingDisclosure(muzaiten::test::ProcessCoordinator &process, const d::HistoryPath &path,
    const std::string &origin, std::string instance)
{
    auto &owner = *process;
    using enum m::RecordKind;
    const auto recording = id("recording"), listingId = id("listing");
    write(owner, "undisclosed-" + listingId, {record(Recording, recording),
        record(Listing, listingId, {{"service", text("alpha")}, {"key", text(listingId)}, {"scope", text("account")}}),
        link(id("link"), origin, listingId, "listing-of", recording)});
    const auto prior = owner.sourceIndex();
    const auto held = prior->find(recording);
    require(held && !std::get<d::ListingSourceAddress>(held->sources.front().address).instance,
        "An unobserved private instance should be absent");

    write(owner, "disclosed-" + listingId, {record(Listing, listingId, {{"service", text("alpha")},
        {"key", text(listingId)}, {"scope", text("account")}, {"instance", text(instance)}})});
    const auto snapshot = owner.sourceIndex();
    const auto disclosed = snapshot->find(recording);
    require(snapshot->revision() == prior->revision() + 1 && disclosed
        && std::get<d::ListingSourceAddress>(disclosed->sources.front().address).instance == instance
        && !std::get<d::ListingSourceAddress>(held->sources.front().address).instance,
        "Completing a listing instance left stale private coordinates in the source index");

    const rt::SourceWindow window{rt::SourceOccurrence{"play", recording,
        rt::OccurrenceSource{listingId, "conn", {}}, {}}};
    rt::SourceAvailability matching, different;
    allow(matching, listingId, route("conn", "alpha", instance));
    allow(different, listingId, route("conn", "alpha", "other-instance"));
    expect(rt::decideSources(snapshot, window, matching, {}), 0, rt::SourceReason::Original, listingId, "conn");
    expect(rt::decideSources(snapshot, window, different, {}), 0, rt::SourceReason::Unavailable, "");

    projections = 0;
    write(owner, "different-" + listingId, {listing(listingId, "alpha", "different-account")});
    require(owner.sourceIndex() == snapshot && projections == 0,
        "An unaccepted member claim changed the held listing instance");
    verifyReopen(process, path, {recording});
    const auto reopened = process->sourceIndex();
    expect(rt::decideSources(reopened, window, matching, {}), 0, rt::SourceReason::Original, listingId, "conn");
    expect(rt::decideSources(reopened, window, different, {}), 0, rt::SourceReason::Unavailable, "");
}

void measureChange(d::DomainCoordinator &owner, std::string_view tier, const std::string &recording,
    const std::string &origin)
{
    const auto added = id("file");
    const auto command = std::string(tier) + "-one-source";
    auto prior = owner.sourceIndex();
    const auto heapBefore = allocated(), rssBefore = resident();
    projections = sourceWrites = 0;
    const auto start = Clock::now();
    write(owner, command, {file(added), link(id("link"), origin, added, "file-of", recording)});
    const auto wall = ms(Clock::now() - start);
    auto newSnapshot = owner.sourceIndex();
    const auto heapBoth = allocated(), rssBoth = resident();
    require(newSnapshot != prior && !contains(*prior, recording, added) && contains(*newSnapshot, recording, added),
        "Old and new snapshots failed to isolate a committed change");
    require(projections > 0 && projections < 20, "Narrow update projected unrelated recordings");
    const auto calls = projections.load();
    const auto writes = sourceWrites.load();
    require(writes == 1, "Narrow update wrote more than one source group");
    prior.reset();
    const auto beforeNoop = Clock::now();
    write(owner, command + "-no-op", {});
    const auto noop = ms(Clock::now() - beforeNoop);
    const auto heapOne = allocated(), rssOne = resident();
    require(owner.sourceIndex() == newSnapshot && projections == calls && sourceWrites == writes,
        "No-op rebuilt or rewrote a source projection");
    std::cout << tier << " one-source ms=" << wall << " inbound link reads=" << calls
              << " source writes=" << writes << " no-op ms=" << noop << " no-op reads/writes=0/0"
              << " allocated bytes before/both/after=" << heapBefore << '/' << heapBoth << '/' << heapOne
              << " RSS bytes before/both/after=" << rssBefore << '/' << rssBoth << '/' << rssOne << '\n';
}

std::uintmax_t fileBytes(const std::filesystem::path &path)
{
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error == std::errc::no_such_file_or_directory) return 0;
    if (error) throw std::system_error(error);
    return size;
}

muzaiten::test::ProcessCoordinator timedOpen(const AppPaths::Profile &profile, const d::GenerationId &generation,
    bool migrating)
{
    projections = graphSeeds = sourceLoads = sourceWrites = 0;
    const auto heap = allocated(), rss = resident();
    const auto path = take(d::HistoryPath::checked(profile, generation));
    const auto database = QFile::encodeName(QDir(QString::fromStdString(profile.data)).filePath(u"generations/"_s
        + QString::fromStdString(generation.text()) + u"/core.sqlite"_s)).toStdString();
    const auto wal = database + "-wal";
    const auto dbBytes = fileBytes(database), walBytes = fileBytes(wal);
    const auto start = Clock::now();
    auto owner = open(path, d::DomainOpen::ExistingPair);
    const auto elapsed = ms(Clock::now() - start);
    std::cout << (migrating ? "migration" : "reopen") << " ms=" << elapsed
              << " inbound link reads=" << projections << " graph walks=" << graphSeeds
              << " source reads/writes=" << sourceLoads << '/' << sourceWrites
              << " DB bytes before/ready=" << dbBytes << '/' << fileBytes(database)
              << " WAL bytes before/ready=" << walBytes << '/' << fileBytes(wal)
              << " allocated bytes before/ready=" << heap << '/' << allocated()
              << " RSS bytes before/ready=" << rss << '/' << resident() << '\n';
    require((migrating ? (sourceLoads == 1 && graphSeeds == 1)
        : (sourceLoads <= 1 && graphSeeds == 0 && projections == 0 && sourceWrites == 0)),
        "Unexpected source hydration work at ordinary coordinator readiness");
    return owner;
}

int inspect(int argc, char **argv)
{
    require(argc >= 4 && qputenv("MUZAITEN_STATE_ROOT", argv[2]), "Expected isolated profile and generation");
    const auto generation = take(d::GenerationId::parse(argv[3]));
    denyCoreCommit = qEnvironmentVariableIsSet("MZT_TEST_DENY_SOURCE_COMMIT");
    auto owner = timedOpen(StoreGeneration::select().profile(), generation, std::string_view(argv[1]) == "--migrate");
    for (int i = 4; i < argc; ++i) compare(*owner, argv[i]);
    return 0;
}

int readBindingMigration(char **argv)
{
    require(qputenv("MUZAITEN_STATE_ROOT", argv[2]), "Expected a private migration profile");
    const auto generation = take(d::GenerationId::parse(argv[3]));
    const auto profile = StoreGeneration::select();
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    auto reader = d::CoreStore::open(path.corePath());
    if (std::string_view(argv[4]) == "0") {
        require(!reader && reader.error().code == d::CoreErrorCode::Unopened,
            "Read-only Core opened an uninitialized pair");
        return 0;
    }
    const auto core = take(std::move(reader));
    require(take(core.installation()).localGeneration == generation.text(), "Read-only Core changed its installation");
    require(take(take(d::HistoryStore::open(path)).installation()).localGeneration == generation.text(),
        "Read-only History changed its installation");
    return 0;
}

QString media(const QDir &dir, const QString &name, int frequency = 440)
{
    const auto path = dir.filePath(name);
    QProcess ffmpeg;
    ffmpeg.start(u"ffmpeg"_s, {u"-v"_s, u"error"_s, u"-f"_s, u"lavfi"_s,
        u"-i"_s, u"sine=frequency=%1:sample_rate=48000"_s.arg(frequency),
        u"-t"_s, u"0.15"_s, u"-threads"_s, u"1"_s, u"-c:a"_s, u"flac"_s, path});
    require(ffmpeg.waitForFinished(10000) && ffmpeg.exitCode() == 0, "Could not create private audio");
    return path;
}

const QByteArray beforeCode("00000000-0000-4000-8000-000000000020");
const QByteArray afterCode("00000000-0000-4000-8000-000000000021");

void retag(const QString &path, const char *title, const char *position, const QByteArray &code, bool genre = true)
{
    const auto native = path.toUtf8();
    TagLib::FileRef file(native.constData(), false);
    require(!file.isNull(), "Could not open private audio for retag");
    TagLib::PropertyMap props;
    props.insert("TITLE", TagLib::String(title, TagLib::String::UTF8));
    props.insert("ALBUM", {TagLib::String("Synthetic Album")});
    props.insert("ARTIST", {TagLib::String("Synthetic Performer")});
    props.insert("ALBUMARTIST", {TagLib::String("Synthetic Album Artist")});
    props.insert("TRACKNUMBER", {TagLib::String(position)});
    props.insert("DISCNUMBER", {TagLib::String("1")});
    if (!code.isEmpty()) props.insert("MUSICBRAINZ_TRACKID", TagLib::String(code.constData(), TagLib::String::UTF8));
    props.insert("WORK", {TagLib::String("Synthetic Work")});
    props.insert("MUSICBRAINZ_WORKID", {TagLib::String("00000000-0000-4000-8000-000000000023")});
    props.insert("MUSICBRAINZ_RELEASEGROUPID", {TagLib::String("00000000-0000-4000-8000-000000000024")});
    props.insert(genre ? "GENRE" : "OTHER", {TagLib::String("Jazz")});
    require(file.file()->setProperties(props).isEmpty() && file.file()->save(), "Could not write private fixture tags");
}

void stamp(const QString &path, long nanoseconds)
{
    const auto name = path.toUtf8();
    const timespec times[]{{0, UTIME_OMIT}, {1770012345, nanoseconds}};
    require(utimensat(AT_FDCWD, name.constData(), times, 0) == 0, "Could not stamp private fixture");
}

struct ScanRuntime {
    muzaiten::native::EventLoop *loop = &muzaiten::native::EventLoop::requireCurrent();
    RuntimeHost host{RuntimeHost::Mode::Threaded, [] { return new RuntimeTest::InertPlayback; }};
    CoreClient caller{host};
    std::optional<bool> stopped;
    QVector<ScanOutcome> outcomes;
    QStringList committedPaths, notices;
    QString failure, notice;
    std::vector<muzaiten::native::ScopedConnection> conns;

    ScanRuntime(const StoreGeneration &profile, const d::GenerationId &generation)
    {
        conns.push_back(host.stopped.connectScoped(caller.aliveToken(), [&](bool clean) { stopped = clean; }));
        conns.push_back(host.scanFinished.connectScoped(caller.aliveToken(), [&](ScanOutcome outcome) { outcomes.push_back(outcome); }));
        conns.push_back(host.notice.connectScoped(caller.aliveToken(), [&](const std::string &message, int) {
            notice = QString::fromStdString(message);
            notices.push_back(notice);
        }));
        conns.push_back(host.tracksCommitted.connectScoped(caller.aliveToken(), [&](const std::vector<Track> &tracks) {
            for (const auto &track : tracks) committedPaths.push_back(QString::fromStdString(track.path));
        }));
        conns.push_back(host.startupFailed.connectScoped(caller.aliveToken(), [&](const auto &) { failure = u"Runtime startup failed"_s; }));
        host.start(profile, generation);
        require(QTest::qWaitFor([&] { return caller.isReady() || !failure.isEmpty(); }, 20000)
            && caller.isReady(), "Threaded scan runtime did not become ready");
        waitIdle();
    }
    ~ScanRuntime()
    {
        if (!stopped) {
            host.shutdown();
            (void)QTest::qWaitFor([&] { return stopped.has_value(); }, 8000);
        }
    }
    void waitIdle()
    {
        for (int i = 0; i < 600; ++i) {
            const auto idle = await<Async::Result<bool>>([&](auto reply) {
                caller.queryValue(caller.aliveToken(), [](AppCore &core) { return core.scanService()->idle(); }, std::move(reply));
            });
            require(idle.ok(), "Runtime scan state request failed");
            if (*idle.value) return;
            QTest::qWait(10);
        }
        throw std::runtime_error("Runtime scanner did not drain");
    }
    void stop()
    {
        host.shutdown();
        require(QTest::qWaitFor([&] { return stopped.has_value(); }, 10000) && *stopped,
            "Isolated scan runtime did not stop cleanly");
    }
    ScanOutcome scan(const QString &root, bool force = false, bool cancel = false, bool enabled = false,
        const QString &priority = {})
    {
        outcomes.clear();
        committedPaths.clear();
        notices.clear();
        caller.post([root, force, cancel, enabled, priority](AppCore &core) {
            if (enabled) {
                ScanRoot configured;
                configured.path = root.toStdString();
                configured.name = "Fixture source";
                if (!core.database()->saveScanRoot(configured)) return;
                core.scanService()->scanEnabledSourceDirectories(force);
            } else if (force) {
                ScanRoot configured;
                configured.path = root.toStdString();
                core.scanService()->scanSourceRoots({configured}, true);
            } else {
                core.scanService()->startScan(root.toStdString());
            }
            if (!priority.isEmpty()) core.scanService()->ensureDirectoryScanned(priority.toStdString());
            if (cancel) core.scanService()->cancel();
        });
        const bool finished = QTest::qWaitFor([&] {
            return std::ranges::any_of(outcomes, [](const auto &result) { return !result.background; });
        }, 10000);
        require(finished, "Ordinary scan post never emitted a foreground receipt. Last notice: " + notice.toStdString());
        const auto found = std::ranges::find_if(outcomes, [](const auto &result) { return !result.background; });
        const auto outcome = *found;
        require(outcome.error.empty(), outcome.error);
        waitIdle();
        return outcome;
    }
};

struct Captured {
    d::FilePlacement placement;
    d::CoreStore::CurrentFileCapture capture;
    std::string edition;
    MetadataBlob::FullMetadata metadata;
};

Captured capture(const d::CorePath &corePath, const QString &root, std::string_view name)
{
    auto reader = take(d::CoreStore::open(corePath));
    const auto token = take(reader.fileRoot(root.toStdString()));
    require(token.has_value(), "Core has no scanner root");
    auto placement = take(reader.filePlacement(token->root, name));
    require(placement.has_value(), "Core has no native placement");
    auto file = take(reader.currentFileCapture(placement->handle.file));
    require(file && file->track, "Core has no successful release-track capture");
    auto held = take(reader.find(*file->track));
    require(held && held->release, "Captured track has no held edition");
    auto archive = MetadataBlob::decodeChecked(
        std::span<const std::uint8_t>(file->archive.data(), file->archive.size()), file->archiveSize, 262144);
    require(archive.has_value(), "Local archive no longer decodes");
    return {std::move(*placement), std::move(*file), *held->release, std::move(*archive)};
}

std::string capturedSubject(const Captured &file, std::string_view kind)
{
    const auto found = std::ranges::find_if(file.capture.subjectEvidence, [&](const auto &entry) {
        return m::prefix(entry.first) == kind;
    });
    require(found != file.capture.subjectEvidence.end(), "Assigned subject missing from current capture");
    return found->first;
}

using Credits = std::vector<std::pair<std::string, std::string>>;

Credits capturedCredits(const d::CorePath &path, const Captured &file, const std::string &subject)
{
    const auto reader = take(d::CoreStore::open(path));
    const auto found = std::ranges::find(file.capture.subjectEvidence, subject, &std::pair<std::string, std::string>::first);
    require(found != file.capture.subjectEvidence.end(), "Current subject evidence is missing");
    const auto evidence = take(reader.find(found->second));
    require(evidence.has_value(), "Current subject evidence is not held");
    const auto body = m::decodeRecord(evidence->body);
    const auto *fields = m::member(m::member(body, "value"), "fields");
    require(fields != nullptr, "Missing captured fields");
    Credits result;
    for (const auto &credit : m::items(m::member(*fields, "credits")))
        result.emplace_back(m::textMember(credit, "name"), m::textMember(credit, "artist"));
    return result;
}

std::string capturedCredit(const d::CorePath &path, const Captured &file, const std::string &subject)
{
    const auto credits = capturedCredits(path, file, subject);
    require(credits.size() == 1, "Synthetic credit not bound to its own subject");
    return credits.front().second;
}

rt::SourceWindow localWindow(const Captured &a, const Captured &b)
{
    return {rt::SourceOccurrence{"local-a", a.capture.recording,
                rt::OccurrenceSource{a.placement.handle.file, {}, a.capture.track}, a.edition},
        rt::SourceOccurrence{"local-a-copy", a.capture.recording,
                rt::OccurrenceSource{a.placement.handle.file, {}, a.capture.track}, a.edition},
        rt::SourceOccurrence{"local-b", b.capture.recording,
                rt::OccurrenceSource{b.placement.handle.file, {}, b.capture.track}, b.edition}};
}

void captureRetry(d::DomainCoordinator &owner, const d::CorePath &path, const QString &root,
    const QString &target, const Captured &first)
{
    const auto scan = take(submit<d::CoreCommandOutcome>(owner, d::CoreCommand{
        "read-guard-root", d::BeginFileScan{root.toStdString()}, {}}));
    const auto relative = QFileInfo(target).fileName().toStdString();
    const auto trigger = take(submit<d::CoreCommandOutcome>(owner, d::CoreCommand{"read-guard-mark",
        d::UpdateFilePlacements{*scan.fileScan, {{relative, first.placement.handle.version, first.placement.signature, true}}}, {}}));
    auto track = std::make_shared<Track>();
    MetadataBlob::FullMetadata full;
    auto witness = TagReader{}.readObserved(target.toStdString(), first.placement.signature, *track, full);
    require(witness.has_value(), "Could not obtain actual read witness");
    const auto archive = MetadataBlob::encode(full);
    track->fullMetadataBlob = archive.data;
    track->fullMetadataRawSize = archive.rawSize;
    const d::FileCaptureTarget selected{*scan.fileScan, relative, trigger.filePlacements.front(), witness->signature};
    const d::CoreCommand original{"read-guard-capture", d::CompleteFileCapture{selected, *witness,
        muzaiten::scanner::fileTagCaptureFromTrack(*track)}, {}};
    auto staleReader = take(d::CoreStore::open(path));
    const auto prior = take(staleReader.currentFileCapture(first.placement.handle.file));
    const auto index = owner.sourceIndex();
    denyCoreCommit = true;
    const auto refused = submit<d::CoreCommandOutcome>(owner, original);
    require(!refused && refused.error().code == d::CoreErrorCode::Storage && !denyCoreCommit,
        "Injected commit refusal did not stop completed capture");
    require(owner.sourceIndex() == index
        && take(take(d::CoreStore::open(path)).currentFileCapture(first.placement.handle.file))->version == prior->version,
        "Refused capture changed current evidence or published availability");
    const auto admitted = take(submit<d::CoreCommandOutcome>(owner, original));
    require(!admitted.replayed, "Failed capture retained a receipt");
    require(admitted.fileCapture && admitted.fileCapture->evidence == first.capture.evidence,
        "A forced reread of equal facts minted another evidence ID");
    const auto failed = submit<d::CoreCommandOutcome>(owner, d::CoreCommand{
        "fresh-parse-for-settled-version", original.body, {}});
    require(!failed && failed.error().code == d::CoreErrorCode::StaleRevision, "Settled version admitted fresh command");
    auto changedWitness = *witness;
    ++changedWitness.ctimeNanoseconds;
    const auto conflict = submit<d::CoreCommandOutcome>(owner, d::CoreCommand{
        original.id, d::CompleteFileCapture{selected, changedWitness,
            muzaiten::scanner::fileTagCaptureFromTrack(*track)}, {}});
    require(!conflict && conflict.error().code == d::CoreErrorCode::Rejected, "Receipt admitted altered witness");
    require(prior && take(staleReader.currentFileCapture(first.placement.handle.file))->version == prior->version,
        "Pinned reader moved during a capture commit");
    const auto later = take(submit<d::CoreCommandOutcome>(owner, d::CoreCommand{
        "read-guard-new-epoch", d::BeginFileScan{root.toStdString()}, {}}));
    const auto requeued = take(submit<d::CoreCommandOutcome>(owner, d::CoreCommand{"read-guard-requeue",
        d::UpdateFilePlacements{*later.fileScan, {{relative, admitted.fileCapture->handle.version,
            witness->signature, true}}}, {}}));
    const auto replacement = QDir(root).filePath(u"substitute.flac"_s);
    require(QFile::copy(target, replacement), "Could not create private substitute audio");
    stamp(replacement, *witness->signature.mtimeNanoseconds);
    const auto saved = QDir(root).filePath(u"saved.flac"_s);
    require(QFile::rename(target, saved) && QFile::rename(replacement, target), "Could not substitute fixture audio");
    const d::FileCaptureTarget selectedAgain{*later.fileScan, relative, requeued.filePlacements.front(), witness->signature};
    const auto substitute = submit<d::CoreCommandOutcome>(owner, d::CoreCommand{
        "read-guard-replaced", d::CompleteFileCapture{selectedAgain, *witness,
            muzaiten::scanner::fileTagCaptureFromTrack(*track)}, {}});
    require(!substitute && substitute.error().code == d::CoreErrorCode::StaleRevision,
        "An equal-signature replacement authorized an earlier buffer");
    require(QFile::remove(target) && QFile::rename(saved, target), "Could not restore fixture audio");
    const auto replay = take(submit<d::CoreCommandOutcome>(owner, original));
    require(replay.replayed && replay.fileCapture->handle == admitted.fileCapture->handle,
        "Replay after a newer placement did not return the original version");
}

d::CoreCommand lostCaptureCommand(const d::CorePath &path, const QString &mediaPath)
{
    const auto reader = take(d::CoreStore::open(path));
    auto pending = take(reader.pendingFileRead(mediaPath.toStdString()));
    require(pending.has_value(), "Missing pending capture for lost acknowledgement");
    Track track;
    MetadataBlob::FullMetadata full;
    const auto witness = TagReader{}.readObserved(pending->absolutePath, pending->target.signature, track, full);
    require(witness.has_value(), "Could not witness real media before lost acknowledgement");
    const auto archive = MetadataBlob::encode(full);
    track.fullMetadataBlob = archive.data;
    track.fullMetadataRawSize = archive.rawSize;
    return {"lost-file-capture", d::CompleteFileCapture{pending->target, *witness,
        muzaiten::scanner::fileTagCaptureFromTrack(track)}, {}};
}

int dropAck(const char *generationId, const char *nativePath)
{
    const auto profile = StoreGeneration::select();
    const auto generation = take(d::GenerationId::parse(generationId));
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    auto writer = open(path, d::DomainOpen::ExistingPair);
    auto command = lostCaptureCommand(path.corePath(), QString::fromUtf8(nativePath));
    dropCaptureAck = true;
    take(submit<d::CoreCommandOutcome>(*writer, std::move(command)));
    throw std::runtime_error("Capture unexpectedly acknowledged after injected process loss");
}

void replayAfterProcessLoss(muzaiten::test::ProcessCoordinator &owner, const d::HistoryPath &path,
    const d::GenerationId &generation, const QString &mediaPath)
{
    const auto original = lostCaptureCommand(path.corePath(), mediaPath);
    const auto &attempt = std::get<d::CompleteFileCapture>(original.body);
    owner.reset();

    QProcess process;
    process.start(QCoreApplication::applicationFilePath(),
        {u"--drop-capture-ack"_s, QString::fromStdString(generation.text()), mediaPath});
    require(process.waitForFinished(20000) && process.exitStatus() == QProcess::CrashExit
        && process.readAllStandardOutput().contains("Capture committed before acknowledgement"),
        "Fixture process did not die at committed capture");
    owner = open(path, d::DomainOpen::ExistingPair);
    const auto reopened = take(take(d::CoreStore::open(path.corePath())).currentFileCapture(attempt.target.handle.file));
    require(reopened && reopened->version == attempt.target.handle.version + 1,
        "Committed unacknowledged file capture did not survive restart");
    const auto next = take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{
        "new-epoch-after-capture-loss", d::BeginFileScan{QFileInfo(mediaPath).absolutePath().toStdString()}, {}}));
    retag(mediaPath, "Newest", "1", afterCode, false);
    stamp(mediaPath, 908000000);
    const auto newWitness = scanPathWitness(mediaPath.toStdString());
    require(newWitness.has_value(), "Could not witness later synthetic retag");
    take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{"requeue-after-capture-loss",
        d::UpdateFilePlacements{*next.fileScan, {{attempt.target.relativePath, reopened->version, newWitness->signature}}}, {}}));
    auto newest = lostCaptureCommand(path.corePath(), mediaPath);
    newest.id = "newer-file-capture-after-process-loss";
    const auto current = take(submit<d::CoreCommandOutcome>(*owner, std::move(newest)));
    require(current.fileCapture && current.fileCapture->evidence != reopened->evidence
        && current.fileCapture->recording != reopened->recording,
        "Later capture with a conflicting MBID reused the original recording or evidence");
    const auto replay = take(submit<d::CoreCommandOutcome>(*owner, original));
    require(replay.replayed && replay.fileCapture && replay.fileCapture->evidence == reopened->evidence
        && replay.fileCapture->recording == reopened->recording && replay.fileCapture->handle.version == reopened->version,
        "Lost acknowledgement did not return the original capture receipt");
}

void qualifiesSharing(const d::CorePath &path, const Captured &captured, const QDir &scratch,
    std::string_view label = "scan", const std::vector<std::string> &priorHeads = {})
{
    auto reader = take(d::CoreStore::open(path));
    std::set<std::string> pending{captured.placement.handle.file, captured.capture.recording, captured.edition};
    pending.insert(priorHeads.begin(), priorHeads.end());
    for (const auto &[subject, evidence] : captured.capture.subjectEvidence) {
        pending.insert(subject);
        pending.insert(evidence);
    }
    for (const auto &source : take(reader.recordingSources(captured.capture.recording))) {
        for (const auto &binding : source.bindings) {
            pending.insert(binding.links.begin(), binding.links.end());
            pending.insert(binding.playsRecording.begin(), binding.playsRecording.end());
        }
    }

    std::set<std::string, std::less<>> seen;
    std::map<std::pair<m::RecordKind, std::string>, m::Bytes> named;
    while (!pending.empty()) {
        auto id = pending.extract(pending.begin()).value();
        if (!seen.insert(id).second) continue;
        require(seen.size() <= 128, "Fixture export exceeded its bounded record set");
        auto held = take(reader.find(id));
        if (!held) continue;
        if (held->kind == "track") {
            pending.insert(*held->release);
            continue;
        }
        const auto kind = m::recordKind(held->kind);
        auto body = m::decodeRecord(held->body);
        m::recordReferences(m::Carrier::Mzt, kind, body,
            [&](std::string_view ref, m::ReferenceSlot) { if (!seen.contains(ref)) pending.emplace(ref); });
        named.emplace(std::pair(kind, id), m::encodeNamed(kind, body));
    }
    auto header = object({{"format", text("mzt")}, {"kind", text("playlist")}, {"profile", text("private")},
        {"version", number(1)}, {"draft", number(6)}, {"playlist", text(id("playlist"))},
        {"revision", text(id("revision"))}});
    const m::TransformOptions options;
    m::TransformContext context(options);
    m::TransformRecords records(&context.memory);
    for (const auto &[key, bytes] : named) records.emplace_back(key.first, bytes, &context.memory);
    using enum m::RecordKind;
    auto occurrence = object({{"id", text(id("occurrence"))}, {"recording", text(captured.capture.recording)},
        {"status", text("resolved")}, {"display", m::object()}});
    records.emplace_back(Occurrence, m::encodeNamed(Occurrence, occurrence), &context.memory);
    const auto output = qEnvironmentVariable("MZT_TEST_SCAN_TWIN_DIR", scratch.path());
    const auto privatePath = std::filesystem::path(output.toStdString()) / (std::string(label) + "-private.mzt");
    const auto sharedPath = privatePath.parent_path() / (std::string(label) + "-shared.mzt");
    m::writeCheckedDocument(m::Carrier::Mzt, header, records, privatePath, context, true);
    (void)m::projectSharingDocument(privatePath, sharedPath);
    require(m::readDocumentFile(privatePath).carrier == m::Carrier::Mzt
        && m::readDocumentFile(sharedPath).carrier == m::Carrier::Mzt, "Native reader refused real captured facts");
    for (const auto &file : {privatePath, sharedPath}) {
        auto twin = file;
        twin += ".jsonl";
        std::ostringstream diagnostics;
        (void)m::dumpDocumentTwin(file, twin, diagnostics);
        if (file == sharedPath) {
            std::ifstream read(twin);
            const std::string data{std::istreambuf_iterator<char>(read), {}};
            require(data.find(captured.placement.handle.file) == data.npos && data.find(scratch.path().toStdString()) == data.npos
                && data.find("private-metadata/1") == data.npos && data.find("org.muzaiten.file-tags") == data.npos
                && data.find(captured.capture.recording) != data.npos, "Ordinary sharing leaked local scan facts");
        }
    }
}

void retagCredits(const QString &path, const char *position, std::initializer_list<const char *> names,
    const char *display, long fraction, const QByteArray &artistCode = {})
{
    retag(path, "Credits", position, beforeCode);
    TagLib::FileRef file(path.toUtf8().constData(), false);
    auto props = file.file()->properties();
    TagLib::StringList artists;
    for (const auto *name : names) artists.append(name);
    props.replace("ARTISTS", artists);
    props.replace("ARTIST", TagLib::StringList{display});
    if (!artistCode.isEmpty()) props.replace("MUSICBRAINZ_ARTISTID", TagLib::StringList{artistCode.constData()});
    require(file.file()->setProperties(props).isEmpty() && file.file()->save(), "Could not write synthetic credits");
    stamp(path, fraction);
}

d::LinkKey slotKey(const Captured &file)
{
    return {file.placement.handle.file, "file-of", d::EntityTarget{*file.capture.track}};
}

int scanFileRatings(const QString &directory)
{
    QTemporaryDir scratch;
    require(scratch.isValid() && qputenv("MUZAITEN_STATE_ROOT", scratch.filePath(u"ratings"_s).toUtf8()),
        "Missing private rating scan profile");
    const auto profile = StoreGeneration::select();
    const auto generation = d::GenerationId::mint();
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    const auto &corePath = path.corePath();
    auto owner = open(path, d::DomainOpen::InitializePair);
    owner.reset();

    {
        ScanRuntime run(profile, generation);
        run.scan(directory);
        run.stop();
    }
    {
        ScanRuntime restarted(profile, generation);
        restarted.stop();
    }
    const auto reader = take(d::CoreStore::open(corePath));
    const auto install = take(reader.installation());
    const auto token = take(reader.fileRoot(directory.toStdString()));
    require(token.has_value(), "Missing rating fixture root");
    const auto placements = take(reader.filePlacements(token->root, "", d::maxFilePlacementPage));
    QJsonObject rows;
    for (const auto &file : placements) {
        const auto capture = take(reader.currentFileCapture(file.handle.file));
        require(capture && capture->version == file.handle.version && capture->signature == file.signature,
            "A rating fixture has no current committed capture after restart");
        const auto rating = capture->ratingObservation();
        require(rating.has_value(), "A verified rating capture cannot be decoded");
        const auto selected = take(reader.groupedAnnotations(install.listener, capture->recording, "rating/1"));
        require(selected.heads.empty(), "Reading a file emitted a user rating");

        const auto raw = [](const std::optional<std::vector<std::string>> &list) {
            if (!list) return QJsonValue(QJsonValue::Null);
            QJsonArray arr;
            for (const auto &item : *list) arr.append(QString::fromStdString(item));
            return QJsonValue(arr);
        };
        rows.insert(QString::fromStdString(file.relativePath), QJsonObject{
            {u"exact"_s, rating->value ? QJsonValue(*rating->value) : QJsonValue(QJsonValue::Null)},
            {u"rating"_s, raw(rating->fields.rating)}, {u"fmps"_s, raw(rating->fields.fmps)}});
    }
    std::cout << QJsonDocument(rows).toJson(QJsonDocument::Compact).constData() << '\n';
    return 0;
}

d::CoreCommand ratingCommand(const d::CorePath &core, const QString &file, std::string command,
    std::optional<unsigned> value)
{
    auto selected = take(take(d::CoreStore::open(core)).ratingSelection(file.toStdString()));
    require(selected.has_value(), "Real scan did not provide an accepted rating selection");
    return {std::move(command), d::EditLocalRating{std::move(*selected), 123, {value}}, {}};
}

int crashRating(char **argv)
{
    const auto profile = StoreGeneration::select();
    const auto path = take(d::HistoryPath::checked(profile.profile(), take(d::GenerationId::parse(argv[2]))));
    auto command = ratingCommand(path.corePath(), QString::fromUtf8(argv[3]), argv[4], 87);
    auto owner = open(path, d::DomainOpen::ExistingPair);
    crashRatingBeforeCommit = std::string_view(argv[5]) == "before";
    dropRatingAck = !crashRatingBeforeCommit;
    take(submit<d::CoreCommandOutcome>(*owner, std::move(command)));
    throw std::runtime_error("Rating unexpectedly acknowledged across process loss");
}

QByteArray fileContents(const QString &path)
{
    QFile file(path);
    require(file.open(QIODevice::ReadOnly), "Unable to read synthetic media");
    return file.readAll();
}

std::vector<std::vector<std::optional<std::string>>> coreSql(const StoreGeneration &profile,
    const d::GenerationId &generation, const char *sql, std::initializer_list<std::string_view> binds = {})
{
    const auto dbPath = QDir(QString::fromStdString(profile.profile().data)).filePath(
        u"generations/"_s + QString::fromStdString(generation.text()) + u"/core.sqlite"_s);
    sqlite3 *raw = nullptr;
    require(sqlite3_open_v2(QFile::encodeName(dbPath).constData(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK,
        "Cannot open Core SQLite for test inspection");
    const auto closeDb = qScopeGuard([&] { sqlite3_close(raw); });
    sqlite3_stmt *stmt = nullptr;
    require(sqlite3_prepare_v2(raw, sql, -1, &stmt, nullptr) == SQLITE_OK, sqlite3_errmsg(raw));
    const auto finalize = qScopeGuard([&] { sqlite3_finalize(stmt); });
    int idx = 1;
    for (const auto &value : binds) {
        require(sqlite3_bind_text(stmt, idx++, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT) == SQLITE_OK,
            sqlite3_errmsg(raw));
    }
    std::vector<std::vector<std::optional<std::string>>> rows;
    const int cols = sqlite3_column_count(stmt);
    while (true) {
        const int rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE) break;
        require(rc == SQLITE_ROW, sqlite3_errmsg(raw));
        auto &row = rows.emplace_back();
        row.reserve(cols);
        for (int c = 0; c < cols; ++c) {
            if (sqlite3_column_type(stmt, c) == SQLITE_NULL) {
                row.emplace_back(std::nullopt);
            } else {
                const auto *text = reinterpret_cast<const char *>(sqlite3_column_text(stmt, c));
                row.emplace_back(std::string(text ? text : "", static_cast<std::size_t>(sqlite3_column_bytes(stmt, c))));
            }
        }
    }
    return rows;
}

void waitRatingIdle(ScanRuntime &runtime)
{
    require(QTest::qWaitFor([&] {
        const auto idle = await<Async::Result<bool>>([&](auto reply) {
            runtime.caller.queryValue(runtime.caller.aliveToken(), [](AppCore &core) {
                return !core.ratingSyncService()->running();
            }, std::move(reply));
        });
        return idle.ok() && *idle.value;
    }, 15000), "Rating worker did not become idle");
}

std::pair<std::string, d::RatingIntentState> rateThroughRuntime(ScanRuntime &runtime, const d::CorePath &core,
    const QString &file, int score)
{
    std::optional<RatingEditAck> ack;
    runtime.caller.post([&runtime, &ack, file, score](AppCore &app) {
        auto *ratings = app.ratingSyncService();
        const auto done = [&runtime, &ack](RatingEditAck reply) {
            muzaiten::native::postGuarded(*runtime.loop, runtime.caller.aliveToken(), [&ack, reply = std::move(reply)]() mutable {
                ack = std::move(reply);
            });
        };
        ratings->selectTrackForRating(file.toStdString(), [ratings, score, done](Track selected, std::string error) {
            if (!error.empty()) return done({std::move(error), {}, {}, {}, -1});
            ratings->applyIsolatedRating(selected, score, done);
        });
    });
    require(QTest::qWaitFor([&] { return ack.has_value(); }, 10000), "Timed out waiting for rating acknowledgement");
    require(ack->error.empty() && !ack->edit.empty(), "Rating failed: " + ack->error);
    const auto edit = ack->edit;
    const auto selectedFile = ack->file;
    std::optional<d::RatingIntentState> settledState;
    require(QTest::qWaitFor([&] {
        const auto reader = take(d::CoreStore::open(core));
        const auto rows = take(reader.ratingIntents(edit));
        if (rows.empty() || std::ranges::any_of(rows, [](const auto &row) {
                return row.target.state == d::RatingIntentState::Pending;
            }))
            return false;
        const auto it = std::ranges::find(rows, selectedFile, [](const auto &row) { return row.target.file; });
        settledState = (it != rows.end() ? *it : rows.front()).target.state;
        return true;
    }, 15000), "Rating edit did not settle");
    waitRatingIdle(runtime);
    return {edit, *settledState};
}

QByteArray digest(const QString &path);

void qualifyPublicationRecoveryAndRollback(const QDir &scratch)
{
    namespace scanner = muzaiten::scanner;
    using State = d::RatingIntentState;
    using Action = d::ChangeRatingIntent::Action;
    using PubState = scanner::RatingFilePublication::State;

    const auto prevRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = qScopeGuard([&] { qputenv("MUZAITEN_STATE_ROOT", prevRoot); });
    const auto area = scratch.filePath(u"publication-recovery"_s);
    require(QDir().mkpath(area + u"/profile"_s) && QDir().mkpath(area + u"/media"_s)
        && QDir().mkpath(area + u"/stages"_s), "Missing recovery fixture directories");
    const auto stageRoot = area + u"/stages"_s;
    require(chmod(QFile::encodeName(stageRoot).constData(), 0700) == 0, "Could not secure recovery stage root");
    require(qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(area + u"/profile"_s)), "Could not isolate recovery profile");

    const auto profile = StoreGeneration::select();
    const auto generation = d::GenerationId::mint();
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    const auto &core = path.corePath();
    auto owner = open(path, d::DomainOpen::InitializePair);
    owner.reset();

    const QDir mediaDir(area + u"/media"_s);
    const auto makeFixture = [&](const QString &name, const char *title) {
        const auto p = media(mediaDir, name);
        retag(p, title, "1", {});
        return p;
    };
    const auto setRatingTags = [&](const QString &filePath, const char *ratingText, const char *fmpsText) {
        TagLib::FileRef file(QFile::encodeName(filePath).constData(), false);
        require(!file.isNull(), "Could not open recovery fixture for rating tags");
        auto props = file.file()->properties();
        props.replace("RATING", {TagLib::String(ratingText)});
        props.replace("FMPS_RATING", {TagLib::String(fmpsText)});
        require(file.file()->setProperties(props).isEmpty() && file.file()->save(),
            "Could not save recovery fixture rating tags");
    };
    const auto rollbackDirect = makeFixture(u"rollback-direct.flac"_s, "Rollback Direct");
    const auto rollbackWorker = makeFixture(u"rollback-worker.flac"_s, "Rollback Worker");
    const auto rollbackCrashAfterAck = makeFixture(u"rollback-crash-after-ack.flac"_s, "Rollback Crash After Ack");
    const auto rollbackCrashAfterCleanup = makeFixture(u"rollback-crash-after-cleanup.flac"_s, "Rollback Crash After Cleanup");
    const auto cleanupGateFile = makeFixture(u"cleanup-gate.flac"_s, "Cleanup Gate");
    const auto cancelEdit = makeFixture(u"cancel-external.flac"_s, "Cancel External");
    const auto supersedeEdit = makeFixture(u"supersede-external.flac"_s, "Supersede External");
    const auto matchingCancel = makeFixture(u"matching-cancel.flac"_s, "Matching Cancel");
    const auto matchingSupersede = makeFixture(u"matching-supersede.flac"_s, "Matching Supersede");
    const auto matchingRace = makeFixture(u"matching-race.flac"_s, "Matching Race");
    const auto coreConflict = makeFixture(u"core-conflict.flac"_s, "Core Conflict");
    const auto displacedVacant = makeFixture(u"displaced-vacant.flac"_s, "Displaced Vacant");
    const auto displacedOccupied = makeFixture(u"displaced-occupied.flac"_s, "Displaced Occupied");
    const auto publishedConflict = makeFixture(u"published-conflict.flac"_s, "Published Conflict");
    const auto fsyncUntouched = makeFixture(u"fsync-untouched.flac"_s, "Fsync Untouched");
    const auto fsyncUntouchedCtime = makeFixture(u"fsync-untouched-ctime.flac"_s, "Fsync Untouched Ctime");
    const auto fsyncPublished = makeFixture(u"fsync-published.flac"_s, "Fsync Published");
    const auto fsyncRollback = makeFixture(u"fsync-rollback.flac"_s, "Fsync Rollback");
    setRatingTags(matchingCancel, "85", "0.85");
    setRatingTags(matchingSupersede, "85", "0.85");
    setRatingTags(matchingRace, "85", "0.85");

    const auto noopMovedRoot = area + u"/noop-moved"_s;
    require(QDir().mkpath(noopMovedRoot), "Missing moved-parent noop fixture directory");
    const auto noopCancelMoved = media(QDir(noopMovedRoot), u"noop-cancel-moved.flac"_s);
    const auto noopSupersedeMoved = media(QDir(noopMovedRoot), u"noop-supersede-moved.flac"_s);
    retag(noopCancelMoved, "Noop Cancel Moved", "1", {});
    retag(noopSupersedeMoved, "Noop Supersede Moved", "1", {});
    setRatingTags(noopCancelMoved, "85", "0.85");
    setRatingTags(noopSupersedeMoved, "85", "0.85");

    const auto reorgRootPath = area + u"/reorg-root"_s;
    const auto reorgAlbumPath = reorgRootPath + u"/album"_s;
    require(QDir().mkpath(reorgAlbumPath), "Missing reorg fixture directory");
    const auto reorgFile = media(QDir(reorgAlbumPath), u"reorg.flac"_s);
    retag(reorgFile, "Root Reorg Track", "1", {});

    {
        ScanRuntime runtime(profile, generation);
        runtime.scan(mediaDir.path());
        runtime.scan(noopMovedRoot);
        runtime.scan(reorgRootPath);
        runtime.stop();
    }

    struct PreparedIntent {
        std::int64_t intent;
        std::string edit, attempt;
        std::optional<scanner::CoreRatingStage> stage;
        scanner::RatingFilePublication publication;
    };
    const auto stageJournal = [&](d::DomainCoordinator &writer, const QString &file, unsigned score) -> PreparedIntent {
        const auto editId = id("edit");
        const auto cmd = ratingCommand(core, file, editId, score);
        const auto outcome = take(submit<d::CoreCommandOutcome>(writer, cmd));
        require(outcome.ratingTargets.size() == 1 && outcome.ratingTargets.front().state == State::Pending,
            "Recovery fixture intent was not pending");
        const auto intentId = outcome.ratingTargets.front().id;
        const auto attemptId = id("edit");
        take(submit<d::CoreCommandOutcome>(writer, d::CoreCommand{attemptId,
            d::ChangeRatingIntent{Action::Claim, intentId, {}}, {}}));
        auto stage = scanner::prepareCoreRatingMirror(core, intentId, attemptId, stageRoot.toStdString());
        require(stage.has_value(), "Could not prepare recovery mirror stage");
        auto pub = scanner::RatingFilePublication::prepare(*stage);
        require(pub.has_value(), "Could not prepare recovery publication");
        take(await<d::CoreResult<void>>([&](auto reply) {
            take(writer.recordRatingJournal(writer.aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
        }));
        return {intentId, editId, attemptId, std::move(*stage), std::move(*pub)};
    };
    const auto sideDirs = [&] {
        return mediaDir.entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden);
    };
    const auto intentRow = [&](std::int64_t intentId) {
        const auto rows = coreSql(profile, generation,
            "SELECT i.disposition, p.settled FROM ops_rating_intent i "
            "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
            {std::to_string(intentId)});
        require(rows.size() == 1, "Missing recovery intent row");
        return std::pair{static_cast<State>(std::stoi(*rows[0][0])),
            rows[0][1] ? std::optional<int>(std::stoi(*rows[0][1])) : std::nullopt};
    };

    // 1. Clean publish rollback advancing st_ctim settles as Unchanged and cleans up side/output.
    owner = open(path, d::DomainOpen::ExistingPair);
    {
        auto item = stageJournal(*owner, rollbackDirect, 87);
        const auto before = *scanPathWitness(rollbackDirect.toStdString());
        const auto origBytes = fileContents(rollbackDirect);
        const auto backupPath = item.publication.originalBackupPath();
        QTest::qWait(20);
        require(std::rename(QFile::encodeName(rollbackDirect).constData(), backupPath.c_str()) == 0
            && std::rename(backupPath.c_str(), QFile::encodeName(rollbackDirect).constData()) == 0,
            "Could not simulate directory-rename rollback");
        const auto afterRollback = scanPathWitness(rollbackDirect.toStdString());
        require(afterRollback && afterRollback->device == before.device && afterRollback->inode == before.inode
            && afterRollback->signature == before.signature && *afterRollback != before,
            "Simulated rollback did not advance ctime on the same inode");
        std::optional<ScanReadWitness> published;
        bool untouched = false;
        std::string preserved;
        require(item.publication.settle(&published, &untouched, &preserved) == PubState::Unchanged
            && untouched && preserved.empty() && !published,
            "Rollback with advanced ctime was misclassified instead of Unchanged");
        const auto settledDirect = take(await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
            take(owner->settleRatingPublication(owner->aliveToken(), item.intent, item.attempt, State::Stale, true, {},
                std::move(reply), !untouched));
        }));
        require(settledDirect.disposition == State::Stale && settledDirect.cleanupNeeded
            && intentRow(item.intent) == std::pair{State::Stale, std::optional<int>{1}},
            "Rollback settlement did not retain recoverable cleanup obligation");
        require(item.publication.cleanup(PubState::Unchanged), "Rollback cleanup did not durably remove side output");
        take(await<d::CoreResult<void>>([&](auto reply) {
            take(owner->finishRatingCleanup(owner->aliveToken(), item.intent, item.attempt, std::move(reply)));
        }));
        require(intentRow(item.intent) == std::pair{State::Stale, std::optional<int>{}}
            && sideDirs().isEmpty() && fileContents(rollbackDirect) == origBytes,
            "Rollback cleanup failed to clear journal or side directory");
    }

    // 2. Rollback recovered through CoreRatingWorker does not become ExternalConflict or orphan output.
    {
        auto item = stageJournal(*owner, rollbackWorker, 87);
        const auto backupPath = item.publication.originalBackupPath();
        const auto origBytes = fileContents(rollbackWorker);
        QTest::qWait(20);
        require(std::rename(QFile::encodeName(rollbackWorker).constData(), backupPath.c_str()) == 0
            && std::rename(backupPath.c_str(), QFile::encodeName(rollbackWorker).constData()) == 0,
            "Could not simulate worker rollback");
        const auto intentId = item.intent;
        owner.reset();
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            require(QTest::qWaitFor([&] { return intentRow(intentId).first != State::Pending; }, 10000),
                "Worker did not settle rolled-back intent");
            waitRatingIdle(runtime);
            runtime.stop();
        }
        require(intentRow(intentId) == std::pair{State::Stale, std::optional<int>{}}
            && sideDirs().isEmpty() && fileContents(rollbackWorker) == origBytes,
            "Worker recovery misclassified rolled-back file or orphaned staging output");
        owner = open(path, d::DomainOpen::ExistingPair);
    }

    // 2b. Interruption immediately after rollback settlement (before cleanup) and after cleanup (before cleanup ack).
    for (const bool preCleaned : {false, true}) {
        const auto &target = preCleaned ? rollbackCrashAfterCleanup : rollbackCrashAfterAck;
        auto item = stageJournal(*owner, target, 87);
        const auto backupPath = item.publication.originalBackupPath();
        const auto origBytes = fileContents(target);
        QTest::qWait(20);
        require(std::rename(QFile::encodeName(target).constData(), backupPath.c_str()) == 0
            && std::rename(backupPath.c_str(), QFile::encodeName(target).constData()) == 0,
            "Could not simulate rollback crash fixture");
        std::optional<ScanReadWitness> published;
        bool untouched = false;
        std::string preserved;
        require(item.publication.settle(&published, &untouched, &preserved) == PubState::Unchanged && untouched,
            "Rollback crash fixture did not settle Unchanged");
        const auto settled = take(await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
            take(owner->settleRatingPublication(owner->aliveToken(), item.intent, item.attempt, State::Stale, true, {},
                std::move(reply), !untouched));
        }));
        require(settled.disposition == State::Stale && settled.cleanupNeeded,
            "Rollback settlement did not signal cleanup obligation");
        if (preCleaned) {
            require(item.publication.cleanup(PubState::Unchanged) && sideDirs().isEmpty(),
                "Pre-cleanup did not remove side directory");
        } else {
            require(!sideDirs().isEmpty(), "Expected staged side/output to remain before crash recovery");
        }
        require(intentRow(item.intent) == std::pair{State::Stale, std::optional<int>{1}},
            "Cleanup obligation journal row missing before restart");
        const auto intentId = item.intent;
        owner.reset();
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            require(QTest::qWaitFor([&] { return intentRow(intentId) == std::pair{State::Stale, std::optional<int>{}}; }, 10000),
                "Restart recovery did not complete rollback cleanup obligation");
            waitRatingIdle(runtime);
            require(std::ranges::all_of(runtime.notices, [](const QString &msg) {
                return msg == u"Library metadata complete"_s;
            }), "Rollback cleanup recovery emitted unexpected notices: " + runtime.notices.join(u" | "_s).toStdString());
            runtime.stop();
        }
        require(sideDirs().isEmpty() && fileContents(target) == origBytes,
            "Restart recovery orphaned side/output or modified rolled-back target");
        owner = open(path, d::DomainOpen::ExistingPair);
    }

    // 2c. Pending rollback cleanup obligation gates Claim/Apply, is idempotent, and unblocks after acknowledgement.
    {
        auto item = stageJournal(*owner, cleanupGateFile, 83);
        const auto initialBytes = fileContents(cleanupGateFile);
        bool untouched = false;
        require(item.publication.settle(nullptr, &untouched) == PubState::Unchanged && untouched,
            "Cleanup-gate fixture did not settle Unchanged");
        const auto settled = take(await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
            take(owner->settleRatingPublication(owner->aliveToken(), item.intent, item.attempt, State::Pending, true, {},
                std::move(reply), false));
        }));
        const auto version = take(take(d::CoreStore::open(core)).ratingSelection(cleanupGateFile.toStdString()))->version;
        const auto claim = submit<d::CoreCommandOutcome>(*owner,
            d::CoreCommand{id("edit"), d::ChangeRatingIntent{Action::Claim, item.intent, {}}, {}});
        const auto apply = submit<d::CoreCommandOutcome>(*owner,
            d::CoreCommand{id("edit"), d::ChangeRatingIntent{Action::Apply, item.intent, {}, version}, {}});
        const auto queue = take(take(d::CoreStore::open(core)).ratingIntents(""));
        const auto journals = take(take(d::CoreStore::open(core)).ratingJournals());
        require(settled.cleanupNeeded
            && !claim && claim.error().code == d::CoreErrorCode::StaleRevision
            && !apply && apply.error().code == d::CoreErrorCode::StaleRevision
            && queue.empty() && journals.size() == 1 && journals.front().intent == item.intent,
            "Rollback cleanup obligation did not gate Claim/Apply or surface exclusively via recovery journals");
        require(item.publication.cleanup(PubState::Unchanged) && item.publication.cleanup(PubState::Unchanged),
            "Rollback staging cleanup was not idempotent");
        take(await<d::CoreResult<void>>([&](auto reply) {
            take(owner->finishRatingCleanup(owner->aliveToken(), item.intent, item.attempt, std::move(reply)));
        }));
        const auto retryAttempt = id("edit");
        const auto retryClaim = submit<d::CoreCommandOutcome>(*owner,
            d::CoreCommand{retryAttempt, d::ChangeRatingIntent{Action::Claim, item.intent, {}}, {}});
        require(retryClaim.has_value() && sideDirs().isEmpty() && fileContents(cleanupGateFile) == initialBytes,
            "Cleanup acknowledgement did not unblock subsequent Claim cleanly");
        take(submit<d::CoreCommandOutcome>(*owner,
            d::CoreCommand{id("edit"), d::ChangeRatingIntent{Action::Cancel, item.intent, retryAttempt}, {}}));
    }

    // 3. Pre-publish fence rejection on Cancelled and Superseded preserves terminal state across external edits.
    for (const bool supersede : {false, true}) {
        const auto &target = supersede ? supersedeEdit : cancelEdit;
        auto item = stageJournal(*owner, target, 87);
        if (supersede) {
            take(submit<d::CoreCommandOutcome>(*owner, ratingCommand(core, target, id("edit"), 60)));
        } else {
            take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{id("edit"),
                d::ChangeRatingIntent{Action::Cancel, item.intent, item.attempt}, {}}));
        }
        const auto refused = await<d::CoreResult<void>>([&](auto reply) {
            take(owner->fenceRatingPublication(owner->aliveToken(), item.stage->claim(),
                [&] { item.publication.publish(); }, std::move(reply)));
        });
        require(!refused && refused.error().code == d::CoreErrorCode::StaleRevision,
            "Cancelled or superseded claim passed publication fence");
        const auto external = media(QDir(area), supersede ? u"ext-sup.flac"_s : u"ext-can.flac"_s);
        retag(external, "External Edit After Fence", "1", {});
        const auto extDigest = digest(external);
        require(std::rename(QFile::encodeName(external).constData(), QFile::encodeName(target).constData()) == 0,
            "Could not replace file after fence rejection");
        std::optional<ScanReadWitness> published;
        bool untouched = false;
        std::string preserved;
        require(item.publication.settle(&published, &untouched, &preserved) == PubState::Conflict
            && untouched && preserved.empty(),
            "Pre-publish external edit did not report untouched conflict");
        const auto settled = take(await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
            take(owner->settleRatingPublication(owner->aliveToken(), item.intent, item.attempt, State::ExternalConflict, true, {},
                std::move(reply), !untouched));
        }));
        const auto expectedState = supersede ? State::Superseded : State::Cancelled;
        require(settled.disposition == expectedState && settled.cleanupNeeded
            && item.publication.cleanup(PubState::Conflict),
            "External edit after fence rejection failed to preserve terminal state or clean up output");
        take(await<d::CoreResult<void>>([&](auto reply) {
            take(owner->finishRatingCleanup(owner->aliveToken(), item.intent, item.attempt, std::move(reply)));
        }));
        require(intentRow(item.intent) == std::pair{expectedState, std::optional<int>{}}
            && sideDirs().isEmpty() && digest(target) == extDigest,
            "External edit after pre-publish fence rejection overwrote Cancelled/Superseded or orphaned output");
    }

    // 3b. Cancelled and Superseded already-matching prepared mirrors stay durable across restart.
    for (const bool supersede : {false, true}) {
        const auto &target = supersede ? matchingSupersede : matchingCancel;
        const auto origBytes = fileContents(target);
        auto item = stageJournal(*owner, target, 85);
        require(item.publication.originalBackupPath().empty(), "Expected no-op already-matching manifest");
        if (supersede) {
            take(submit<d::CoreCommandOutcome>(*owner, ratingCommand(core, target, id("edit"), 60)));
        } else {
            take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{id("edit"),
                d::ChangeRatingIntent{Action::Cancel, item.intent, item.attempt}, {}}));
        }
        const auto expectedState = supersede ? State::Superseded : State::Cancelled;
        require(intentRow(item.intent) == std::pair{expectedState, std::optional<int>{0}},
            "Expected unsettled terminal matching intent before restart");
        const auto intentId = item.intent;
        owner.reset();
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            require(QTest::qWaitFor([&] { return intentRow(intentId) == std::pair{expectedState, std::optional<int>{}}; }, 10000),
                "Restart recovery overwrote Cancelled/Superseded already-matching mirror");
            waitRatingIdle(runtime);
            runtime.stop();
        }
        require(intentRow(intentId) == std::pair{expectedState, std::optional<int>{}},
            "Already-matching mirror did not retain terminal state after restart");
        owner = open(path, d::DomainOpen::ExistingPair);
        if (!supersede) {
            require(fileContents(target) == origBytes, "Cancelled already-matching mirror modified file");
            const auto followupEdit = take(submit<d::CoreCommandOutcome>(*owner, ratingCommand(core, target, id("edit"), 70)));
            require(followupEdit.ratingTargets.size() == 1
                && followupEdit.ratingTargets.front().state == State::NeedsApply,
                "Cancelled already-matching mirror was mistakenly treated as delivered by overwriteState");
        }
    }

    // 3b-moved. Cancelled and Superseded no-op manifests preserve terminal state even after parent directory moves.
    {
        auto cancelItem = stageJournal(*owner, noopCancelMoved, 85);
        auto supersedeItem = stageJournal(*owner, noopSupersedeMoved, 85);
        require(cancelItem.publication.originalBackupPath().empty()
            && supersedeItem.publication.originalBackupPath().empty(),
            "Expected no-op manifests for moved-parent recovery test");
        take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{id("edit"),
            d::ChangeRatingIntent{Action::Cancel, cancelItem.intent, cancelItem.attempt}, {}}));
        take(submit<d::CoreCommandOutcome>(*owner, ratingCommand(core, noopSupersedeMoved, id("edit"), 65)));
        const auto cancelBytes = fileContents(noopCancelMoved);
        const auto supersedeBytes = fileContents(noopSupersedeMoved);
        const auto movedAway = noopMovedRoot + u"-away"_s;
        require(QDir().rename(noopMovedRoot, movedAway), "Could not move parent directory away for no-op test");
        const auto cancelId = cancelItem.intent;
        const auto supersedeId = supersedeItem.intent;
        owner.reset();
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            require(QTest::qWaitFor([&] {
                return intentRow(cancelId) == std::pair{State::Cancelled, std::optional<int>{}}
                    && intentRow(supersedeId) == std::pair{State::Superseded, std::optional<int>{}};
            }, 10000), "Moved-parent restart recovery overwrote Cancelled/Superseded no-op intents");
            waitRatingIdle(runtime);
            runtime.stop();
        }
        require(fileContents(movedAway + u"/noop-cancel-moved.flac"_s) == cancelBytes
            && fileContents(movedAway + u"/noop-supersede-moved.flac"_s) == supersedeBytes,
            "Moved-parent no-op recovery disturbed audio bytes");
        owner = open(path, d::DomainOpen::ExistingPair);
    }

    // 3c. Post-verification replacement on an initially matching file settles ExternalConflict, not Matching.
    {
        auto item = stageJournal(*owner, matchingRace, 85);
        require(item.publication.originalBackupPath().empty(), "Expected no-op already-matching manifest for race check");
        std::optional<ScanReadWitness> published;
        bool untouched = false;
        std::string preserved;
        require(item.publication.settle(&published, &untouched, &preserved) == PubState::Matching && untouched,
            "Matching race fixture did not verify Matching before replacement");
        const auto replacement = media(QDir(area), u"matching-replaced-33.flac"_s);
        retag(replacement, "Matching Race", "1", {});
        setRatingTags(replacement, "33", "0.33");
        const auto replacedDigest = digest(replacement);
        require(std::rename(QFile::encodeName(replacement).constData(), QFile::encodeName(matchingRace).constData()) == 0,
            "Could not replace matching fixture before settlement");
        const auto settled = take(await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
            take(owner->settleRatingPublication(owner->aliveToken(), item.intent, item.attempt, State::Matching, true, {},
                std::move(reply), !untouched));
        }));
        require(settled.disposition == State::ExternalConflict && settled.preservedOriginal.empty() && !settled.cleanupNeeded,
            "Post-verification replacement on initially matching file settled Matching instead of ExternalConflict");
        require(intentRow(item.intent) == std::pair{State::ExternalConflict, std::optional<int>{1}}
            && digest(matchingRace) == replacedDigest,
            "Matching race did not persist ExternalConflict receipt");
        const auto intentId = item.intent;
        owner.reset();
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            waitRatingIdle(runtime);
            require(std::ranges::all_of(runtime.notices, [](const QString &msg) {
                return msg == u"Library metadata complete"_s;
            }) && intentRow(intentId) == std::pair{State::ExternalConflict, std::optional<int>{1}},
                "Restart after Matching->ExternalConflict downgrade behaved unexpectedly: "
                + runtime.notices.join(u" | "_s).toStdString());
            runtime.stop();
        }
        owner = open(path, d::DomainOpen::ExistingPair);
    }

    // 3d. Core-detected replacement after worker verification exposes preserved side/original in reply, review, and restart.
    {
        auto item = stageJournal(*owner, coreConflict, 87);
        const auto origDigest = digest(coreConflict);
        const auto backupPath = item.publication.originalBackupPath();
        require(item.publication.publish() == PubState::Published, "Could not publish core-conflict fixture");
        std::optional<ScanReadWitness> verified;
        bool untouched = false;
        std::string preserved;
        require(item.publication.settle(&verified, &untouched, &preserved) == PubState::Published && verified,
            "Core-conflict fixture did not verify Published before replacement");
        Track track;
        MetadataBlob::FullMetadata meta;
        const auto observed = TagReader().readObserved(item.publication.path(), item.publication.preparedFile().signature, track, meta);
        require(observed && observed == verified, "Could not read tags for core-conflict fixture");
        const auto encoded = MetadataBlob::encode(meta);
        track.fullMetadataBlob = encoded.data;
        track.fullMetadataRawSize = encoded.rawSize;
        const auto content = d::binding::FileContentProof::readVerified(mediaDir.path().toStdString(),
            "core-conflict.flac", *observed, track, rawToHex(item.publication.outputDigest()));
        require(content != nullptr, "Could not compute content proof for core-conflict fixture");
        auto read = std::make_shared<d::RatingPublicationRead>(d::RatingPublicationRead{*observed,
            muzaiten::scanner::fileTagCaptureFromTrack(track), content});

        const auto external = media(QDir(area), u"ext-core-conflict.flac"_s);
        retag(external, "External Core Replacement", "1", {});
        const auto extDigest = digest(external);
        require(std::rename(QFile::encodeName(external).constData(), QFile::encodeName(coreConflict).constData()) == 0,
            "Could not replace published file before Core settlement");

        const auto settled = take(await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
            take(owner->settleRatingPublication(owner->aliveToken(), item.intent, item.attempt, State::Published, true, read,
                std::move(reply), true));
        }));
        require(settled.disposition == State::ExternalConflict && settled.preservedOriginal == backupPath && !settled.cleanupNeeded,
            "Core-detected replacement did not return ExternalConflict with preserved original path");
        require(intentRow(item.intent) == std::pair{State::ExternalConflict, std::optional<int>{1}}
            && digest(coreConflict) == extDigest && digest(QFile::decodeName(backupPath.c_str())) == origDigest,
            "Core-detected replacement lost external occupant or preserved original");
        {
            const auto reviewRows = take(take(d::CoreStore::open(core)).ratingReview({}));
            const auto rowIt = std::ranges::find(reviewRows, item.intent, [](const auto &r) { return r.target.id; });
            require(rowIt != reviewRows.end() && rowIt->target.state == State::ExternalConflict
                && rowIt->preservedOriginal == backupPath,
                "ratingReview did not expose preserved original path for Core-detected conflict");
        }
        owner.reset();
        QStringList restartNotices;
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            waitRatingIdle(runtime);
            restartNotices = runtime.notices;
            runtime.stop();
        }
        const auto expectedPath = QFile::decodeName(backupPath.c_str());
        require(std::ranges::any_of(restartNotices, [&](const QString &msg) {
            return msg.contains(expectedPath) && !msg.contains(QChar(0x2014));
        }), "Restart recovery did not disclose preserved original path for Core-detected conflict: "
            + restartNotices.join(u" | "_s).toStdString());
        require(digest(QFile::decodeName(backupPath.c_str())) == origDigest,
            "Restart recovery removed preserved original");
        // Replacing side/original with a dangling or live symlink must not advertise a preserved original.
        {
            const std::string heldBackup = backupPath + "-held";
            require(std::rename(backupPath.c_str(), heldBackup.c_str()) == 0
                && symlink("no-such-object", backupPath.c_str()) == 0,
                "Could not substitute dangling symlink at side/original");
            {
                const auto reviewRows = take(take(d::CoreStore::open(core)).ratingReview({}));
                const auto rowIt = std::ranges::find(reviewRows, item.intent, [](const auto &r) { return r.target.id; });
                require(rowIt != reviewRows.end() && rowIt->preservedOriginal.empty(),
                    "ratingReview advertised a dangling symlink as a preserved original");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                waitRatingIdle(runtime);
                require(std::ranges::none_of(runtime.notices, [&](const QString &msg) {
                    return msg.contains(expectedPath);
                }), "Restart recovery advertised a dangling symlink as a preserved copy");
                struct stat linkStat {};
                require(lstat(backupPath.c_str(), &linkStat) == 0 && S_ISLNK(linkStat.st_mode),
                    "Restart recovery deleted foreign symlink at side/original");
                runtime.stop();
            }
            require(unlink(backupPath.c_str()) == 0
                && symlink(heldBackup.c_str(), backupPath.c_str()) == 0,
                "Could not substitute live symlink at side/original");
            {
                const auto reviewRows = take(take(d::CoreStore::open(core)).ratingReview({}));
                const auto rowIt = std::ranges::find(reviewRows, item.intent, [](const auto &r) { return r.target.id; });
                require(rowIt != reviewRows.end() && rowIt->preservedOriginal.empty(),
                    "ratingReview advertised a live symlink as a preserved original");
            }
            require(unlink(backupPath.c_str()) == 0 && unlink(heldBackup.c_str()) == 0,
                "Could not clean up substituted symlink backup");
        }
        for (const auto &side : sideDirs()) QDir(mediaDir.filePath(side)).removeRecursively();
        owner = open(path, d::DomainOpen::ExistingPair);
    }

    // 3e. Replaced library root between worker verification and settlement rejects stale root inode and recovers cleanly.
    {
        auto item = stageJournal(*owner, reorgFile, 87);
        require(item.publication.publish() == PubState::Published, "Could not publish reorg fixture");
        std::optional<ScanReadWitness> verified;
        bool untouched = false;
        std::string preserved;
        require(item.publication.settle(&verified, &untouched, &preserved) == PubState::Published && verified,
            "Reorg fixture did not verify Published");
        struct stat oldRootStat {}, oldAlbumStat {};
        require(lstat(QFile::encodeName(reorgRootPath).constData(), &oldRootStat) == 0
            && lstat(QFile::encodeName(reorgAlbumPath).constData(), &oldAlbumStat) == 0,
            "Missing initial reorg root stat");
        Track track;
        MetadataBlob::FullMetadata meta;
        const auto observed = TagReader().readObserved(item.publication.path(), item.publication.preparedFile().signature, track, meta);
        require(observed && observed == verified, "Could not read tags for reorg fixture");
        const auto encoded = MetadataBlob::encode(meta);
        track.fullMetadataBlob = encoded.data;
        track.fullMetadataRawSize = encoded.rawSize;
        const auto staleContent = d::binding::FileContentProof::readVerified(reorgRootPath.toStdString(),
            "album/reorg.flac", *observed, track, rawToHex(item.publication.outputDigest()));
        require(staleContent != nullptr && staleContent->root().inode == oldRootStat.st_ino,
            "Could not build pre-reorg content proof");
        auto staleRead = std::make_shared<d::RatingPublicationRead>(
            d::RatingPublicationRead{*observed, muzaiten::scanner::fileTagCaptureFromTrack(track), staleContent});
        const auto publishedHex = digest(reorgFile).toHex().toStdString();

        const auto movedOldRoot = area + u"/reorg-root-old"_s;
        require(QDir().rename(reorgRootPath, movedOldRoot)
            && QDir().mkdir(reorgRootPath)
            && QDir().rename(movedOldRoot + u"/album"_s, reorgAlbumPath),
            "Could not reorganize library root while retaining album and file inodes");
        struct stat newRootStat {}, newAlbumStat {};
        require(lstat(QFile::encodeName(reorgRootPath).constData(), &newRootStat) == 0
            && lstat(QFile::encodeName(reorgAlbumPath).constData(), &newAlbumStat) == 0
            && newRootStat.st_ino != oldRootStat.st_ino
            && newAlbumStat.st_ino == oldAlbumStat.st_ino
            && scanPathWitness(reorgFile.toStdString()) == observed,
            "Root reorganization did not replace root inode while keeping album and file intact");

        const auto rejected = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
            take(owner->settleRatingPublication(owner->aliveToken(), item.intent, item.attempt, State::Published, true, staleRead,
                std::move(reply), true));
        });
        require(!rejected && rejected.error().code == d::CoreErrorCode::StaleRevision,
            "Settlement accepted a stale scan-root inode after library root replacement");
        require(intentRow(item.intent) == std::pair{State::Pending, std::optional<int>{0}},
            "Stale scan-root settlement did not leave journal unsettled for recovery");
        const auto intentId = item.intent;
        owner.reset();
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            require(QTest::qWaitFor([&] { return intentRow(intentId) == std::pair{State::Published, std::optional<int>{1}}; }, 10000),
                "Recovery did not reacquire fresh scan-root proof after root replacement");
            waitRatingIdle(runtime);
            runtime.stop();
        }
        const auto proofRows = coreSql(profile, generation,
            "SELECT w.whole, w.root_device, w.root_inode FROM ops_binding_content w "
            "JOIN ops_file_capture c ON c.file_rid=w.file_rid AND c.version=w.version "
            "JOIN ops_file_placement p ON p.file_rid=w.file_rid "
            "JOIN ops_file_root r ON r.root=p.root "
            "WHERE r.absolute_path=?1 AND p.relative_path='album/reorg.flac'",
            {reorgRootPath.toStdString()});
        require(proofRows.size() == 1 && proofRows[0][0] == publishedHex
            && proofRows[0][1] == std::to_string(newRootStat.st_dev)
            && proofRows[0][2] == std::to_string(newRootStat.st_ino),
            "Recovery committed the stale scan-root inode instead of the replacement root inode");
        require(QDir(reorgAlbumPath).entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
            "Reorg recovery did not retire staging directory");
        // Verify FileContentProof rejects symlinked scan roots and stale root identities.
        {
            const auto currentWitness = scanPathWitness(reorgFile.toStdString()).value();
            Track verifyTrack;
            MetadataBlob::FullMetadata verifyMeta;
            require(TagReader().readObserved(reorgFile.toStdString(), currentWitness.signature, verifyTrack, verifyMeta)
                == currentWitness, "Could not read reorg file for root verification check");
            const auto linkRoot = area + u"/reorg-root-symlink"_s;
            require(symlink(QFile::encodeName(reorgRootPath).constData(), QFile::encodeName(linkRoot).constData()) == 0,
                "Could not create symlinked root fixture");
            require(!d::binding::FileContentProof::readVerified(linkRoot.toStdString(), "album/reorg.flac",
                currentWitness, verifyTrack, publishedHex),
                "FileContentProof::readVerified accepted a symlinked scan root");
            const auto validProof = d::binding::FileContentProof::readVerified(reorgRootPath.toStdString(),
                "album/reorg.flac", currentWitness, verifyTrack, publishedHex);
            require(validProof && validProof->verifyLocation(reorgRootPath.toStdString(), "album/reorg.flac")
                && !validProof->verifyLocation(linkRoot.toStdString(), "album/reorg.flac"),
                "FileContentProof::verifyLocation did not distinguish real and symlinked roots");
            require(unlink(QFile::encodeName(linkRoot).constData()) == 0, "Could not clean up symlinked root");
        }
        owner = open(path, d::DomainOpen::ExistingPair);
    }

    // 4. Crash after external atomic replacement was moved to side/original restores E to vacant library path.
    {
        auto item = stageJournal(*owner, displacedVacant, 87);
        const auto backupPath = item.publication.originalBackupPath();
        const auto external = media(QDir(area), u"ext-displaced.flac"_s);
        retag(external, "User Displaced Replacement", "1", {});
        struct stat extStat {};
        require(lstat(QFile::encodeName(external).constData(), &extStat) == 0, "Missing displaced external fixture");
        const auto extDigest = digest(external);
        require(unlink(QFile::encodeName(displacedVacant).constData()) == 0
            && std::rename(QFile::encodeName(external).constData(), backupPath.c_str()) == 0,
            "Could not simulate crash with displaced replacement in side/original");
        const auto intentId = item.intent;
        owner.reset();
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            require(QTest::qWaitFor([&] { return intentRow(intentId).first == State::ExternalConflict; }, 10000),
                "Worker did not settle displaced-replacement recovery");
            waitRatingIdle(runtime);
            runtime.stop();
        }
        struct stat restoredStat {};
        require(lstat(QFile::encodeName(displacedVacant).constData(), &restoredStat) == 0
            && restoredStat.st_ino == extStat.st_ino && digest(displacedVacant) == extDigest
            && sideDirs().isEmpty(),
            "Recovery left displaced external replacement stranded or orphaned staging files");
        owner = open(path, d::DomainOpen::ExistingPair);
    }

    // 5. Crash with E in side/original while library path is already re-occupied preserves both and surfaces staging path.
    {
        auto item = stageJournal(*owner, displacedOccupied, 87);
        const auto backupPath = item.publication.originalBackupPath();
        const auto externalFirst = media(QDir(area), u"ext-first.flac"_s);
        retag(externalFirst, "First Displaced User File", "1", {});
        const auto externalSecond = media(QDir(area), u"ext-second.flac"_s);
        retag(externalSecond, "Second Occupying User File", "1", {});
        struct stat firstStat {}, secondStat {};
        require(lstat(QFile::encodeName(externalFirst).constData(), &firstStat) == 0
            && lstat(QFile::encodeName(externalSecond).constData(), &secondStat) == 0, "Missing re-occupied fixtures");
        const auto firstDigest = digest(externalFirst);
        const auto secondDigest = digest(externalSecond);
        require(std::rename(QFile::encodeName(externalFirst).constData(), backupPath.c_str()) == 0
            && std::rename(QFile::encodeName(externalSecond).constData(),
                QFile::encodeName(displacedOccupied).constData()) == 0,
            "Could not simulate re-occupied target path with displaced original");
        const auto intentId = item.intent;
        owner.reset();
        QStringList capturedNotices;
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            require(QTest::qWaitFor([&] { return intentRow(intentId) == std::pair{State::ExternalConflict, std::optional<int>{1}}; }, 10000),
                "Worker did not settle re-occupied displacement conflict");
            waitRatingIdle(runtime);
            capturedNotices = runtime.notices;
            runtime.stop();
        }
        struct stat liveStat {}, keptStat {};
        require(lstat(QFile::encodeName(displacedOccupied).constData(), &liveStat) == 0
            && liveStat.st_ino == secondStat.st_ino && digest(displacedOccupied) == secondDigest
            && lstat(backupPath.c_str(), &keptStat) == 0 && keptStat.st_ino == firstStat.st_ino
            && digest(QFile::decodeName(backupPath.c_str())) == firstDigest,
            "Re-occupied recovery overwrote the live occupant or lost the preserved displaced file");
        const auto expectedPath = QFile::decodeName(backupPath.c_str());
        require(std::ranges::any_of(capturedNotices, [&](const QString &msg) {
            return msg.contains(expectedPath) && !msg.contains(QChar(0x2014));
        }), "Recovery notice did not surface the exact preserved staging path: "
            + capturedNotices.join(u" | "_s).toStdString());
        // Clean up the preserved side directory so the final negative control starts clean.
        require(unlink(backupPath.c_str()) == 0, "Could not remove preserved original fixture");
        for (const auto &side : sideDirs()) {
            QDir(mediaDir.filePath(side)).removeRecursively();
        }
        owner = open(path, d::DomainOpen::ExistingPair);
    }

    // 6. Negative control: genuine ExternalConflict after publish() installed output overrides Cancelled and keeps original.
    {
        auto item = stageJournal(*owner, publishedConflict, 87);
        const auto origDigest = digest(publishedConflict);
        const auto backupPath = item.publication.originalBackupPath();
        require(item.publication.publish() == PubState::Published, "Could not publish fixture for conflict negative control");
        take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{id("edit"),
            d::ChangeRatingIntent{Action::Cancel, item.intent, item.attempt}, {}}));
        retag(publishedConflict, "Mutated After Publication", "1", {});
        std::optional<ScanReadWitness> published;
        bool untouched = true;
        std::string preserved;
        require(item.publication.settle(&published, &untouched, &preserved) == PubState::Conflict
            && !untouched && preserved == backupPath,
            "Post-publish mutation did not report modified conflict with preserved original path");
        const auto settledConflict = take(await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
            take(owner->settleRatingPublication(owner->aliveToken(), item.intent, item.attempt, State::ExternalConflict, true, {},
                std::move(reply), !untouched));
        }));
        require(settledConflict.disposition == State::ExternalConflict && settledConflict.preservedOriginal == backupPath
            && !settledConflict.cleanupNeeded,
            "Post-publish conflict did not disclose preserved original");
        require(!item.publication.cleanup(PubState::Conflict),
            "Cleanup unexpectedly removed staging while preserved original remained");
        require(intentRow(item.intent) == std::pair{State::ExternalConflict, std::optional<int>{1}}
            && digest(QFile::decodeName(backupPath.c_str())) == origDigest,
            "Post-publish conflict failed to record ExternalConflict or deleted preserved original");
        require(unlink(backupPath.c_str()) == 0, "Could not clean up conflict negative control backup");
        for (const auto &side : sideDirs()) {
            QDir(mediaDir.filePath(side)).removeRecursively();
        }
    }

    // 7. Directory fsync failures during recovery return Retry, keep journal
    //    unsettled and staging intact, and recover once sync succeeds across all
    //    three recoverable layouts: untouched with output staged, published output
    //    with original staged, and rollback before directory sync.
    {
        const auto failSync = [](int) -> int {
            errno = EIO;
            return -1;
        };
        const auto sidePathFor = [](const scanner::RatingFilePublication &pub) {
            const auto backup = pub.originalBackupPath();
            return backup.substr(0, backup.rfind('/'));
        };
        const auto setFsyncFault = [](const std::string &dirPath) {
            struct stat st {};
            require(stat(dirPath.c_str(), &st) == 0, "Missing directory for fsync fault injection");
            g_failFsyncDev.store(static_cast<std::uint64_t>(st.st_dev), std::memory_order_relaxed);
            g_failFsyncInode.store(static_cast<std::uint64_t>(st.st_ino), std::memory_order_relaxed);
        };
        const auto clearFsyncFault = [] {
            g_failFsyncInode.store(0, std::memory_order_relaxed);
            g_failFsyncDev.store(0, std::memory_order_relaxed);
        };
        const auto guardFault = qScopeGuard(clearFsyncFault);
        const std::string mediaNative = QFile::encodeName(mediaDir.path()).toStdString();

        // 7a. Source untouched with output staged (exact witness).
        {
            auto item = stageJournal(*owner, fsyncUntouched, 87);
            const auto sideDir = sidePathFor(item.publication);
            const auto outputFile = sideDir + "/output";
            const auto origBytes = fileContents(fsyncUntouched);
            std::optional<ScanReadWitness> published;
            bool untouched = false;
            std::string preserved;
            std::string deferReason;
            require(item.publication.settle(&published, &untouched, &preserved, failSync, &deferReason) == PubState::Retry
                && !published && !untouched && preserved.empty()
                && deferReason == "Could not sync rating directory; deferring rating settlement",
                "Exact untouched layout misclassified fsync failure or omitted durability defer reason");
            require(!item.publication.cleanup(PubState::Retry),
                "Cleanup must refuse to delete staging for Retry");

            const auto intentId = item.intent;
            owner.reset();
            for (const std::string &faultDir : {sideDir, mediaNative}) {
                setFsyncFault(faultDir);
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                waitRatingIdle(runtime);
                require(runtime.notices.contains(u"Could not sync rating directory; deferring rating settlement"_s)
                    && !runtime.notices.contains(u"Rating scan root is currently unavailable"_s),
                    "Directory fsync failure reported unavailable scan root instead of durability error");
                runtime.stop();
                clearFsyncFault();
                require(intentRow(intentId) == std::pair{State::Pending, std::optional<int>{0}}
                    && QFileInfo::exists(QFile::decodeName(outputFile.c_str()))
                    && fileContents(fsyncUntouched) == origBytes,
                    "Exact untouched fsync failure settled ExternalConflict or deleted staged output");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(QTest::qWaitFor([&] {
                    return intentRow(intentId) == std::pair{State::Published, std::optional<int>{1}};
                }, 10000), "Exact untouched layout did not recover to Published after fsync fault cleared");
                waitRatingIdle(runtime);
                runtime.stop();
            }
            require(sideDirs().isEmpty(), "Exact untouched recovery left staging behind");
            owner = open(path, d::DomainOpen::ExistingPair);
        }

        // 7a-ctime. Source untouched in content/attributes with advanced ctime and output staged.
        {
            auto item = stageJournal(*owner, fsyncUntouchedCtime, 87);
            const auto sideDir = sidePathFor(item.publication);
            const auto outputFile = sideDir + "/output";
            const auto backupPath = item.publication.originalBackupPath();
            const auto origBytes = fileContents(fsyncUntouchedCtime);
            QTest::qWait(20);
            require(std::rename(QFile::encodeName(fsyncUntouchedCtime).constData(), backupPath.c_str()) == 0
                && std::rename(backupPath.c_str(), QFile::encodeName(fsyncUntouchedCtime).constData()) == 0,
                "Could not advance ctime for untouched fsync fault fixture");
            std::optional<ScanReadWitness> published;
            bool untouched = false;
            std::string preserved;
            require(item.publication.settle(&published, &untouched, &preserved, failSync) == PubState::Retry
                && !published && !untouched && preserved.empty(),
                "Advanced-ctime untouched layout misclassified fsync failure instead of Retry");

            const auto intentId = item.intent;
            owner.reset();
            for (const std::string &faultDir : {sideDir, mediaNative}) {
                setFsyncFault(faultDir);
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                waitRatingIdle(runtime);
                runtime.stop();
                clearFsyncFault();
                require(intentRow(intentId) == std::pair{State::Pending, std::optional<int>{0}}
                    && QFileInfo::exists(QFile::decodeName(outputFile.c_str()))
                    && fileContents(fsyncUntouchedCtime) == origBytes,
                    "Advanced-ctime untouched fsync failure settled ExternalConflict or deleted staged output");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(QTest::qWaitFor([&] {
                    return intentRow(intentId) == std::pair{State::Stale, std::optional<int>{}};
                }, 10000), "Advanced-ctime untouched layout did not settle cleanly after fsync fault cleared");
                waitRatingIdle(runtime);
                runtime.stop();
            }
            require(sideDirs().isEmpty() && fileContents(fsyncUntouchedCtime) == origBytes,
                "Advanced-ctime untouched recovery left staging behind or altered source");
            owner = open(path, d::DomainOpen::ExistingPair);
        }

        // 7b. Published output visible with original staged.
        {
            auto item = stageJournal(*owner, fsyncPublished, 87);
            const auto sideDir = sidePathFor(item.publication);
            const auto backupPath = item.publication.originalBackupPath();
            require(item.publication.publish() == PubState::Published,
                "Could not publish fixture for published-layout fsync fault");
            const auto pubWitness = *scanPathWitness(fsyncPublished.toStdString());
            const auto pubDigest = digest(fsyncPublished);
            std::optional<ScanReadWitness> published;
            bool untouched = false;
            std::string preserved;
            require(item.publication.settle(&published, &untouched, &preserved, failSync) == PubState::Retry
                && !published && !untouched && preserved.empty(),
                "Published layout misclassified fsync failure instead of Retry");

            const auto intentId = item.intent;
            owner.reset();
            for (const std::string &faultDir : {sideDir, mediaNative}) {
                setFsyncFault(faultDir);
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                waitRatingIdle(runtime);
                runtime.stop();
                clearFsyncFault();
                require(intentRow(intentId) == std::pair{State::Pending, std::optional<int>{0}}
                    && QFileInfo::exists(QFile::decodeName(backupPath.c_str()))
                    && digest(fsyncPublished) == pubDigest,
                    "Published fsync failure settled ExternalConflict or altered files");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(QTest::qWaitFor([&] {
                    return intentRow(intentId) == std::pair{State::Published, std::optional<int>{1}};
                }, 10000), "Published layout did not recover after fsync fault cleared");
                waitRatingIdle(runtime);
                runtime.stop();
            }
            require(scanPathWitness(fsyncPublished.toStdString()) == pubWitness
                && digest(fsyncPublished) == pubDigest && sideDirs().isEmpty(),
                "Published recovery repeated publication or left staging behind");
            owner = open(path, d::DomainOpen::ExistingPair);
        }

        // 7c. Rollback moves original back to target before directory sync fails.
        {
            auto item = stageJournal(*owner, fsyncRollback, 87);
            const auto sideDir = sidePathFor(item.publication);
            const auto outputFile = sideDir + "/output";
            const auto backupPath = item.publication.originalBackupPath();
            const auto origBytes = fileContents(fsyncRollback);
            const auto before = *scanPathWitness(fsyncRollback.toStdString());
            require(std::rename(QFile::encodeName(fsyncRollback).constData(), backupPath.c_str()) == 0,
                "Could not move target to side/original for rollback fsync fault");

            const auto intentId = item.intent;
            owner.reset();
            setFsyncFault(mediaNative);
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                waitRatingIdle(runtime);
                runtime.stop();
            }
            clearFsyncFault();
            const auto afterRestore = scanPathWitness(fsyncRollback.toStdString());
            require(afterRestore && afterRestore->device == before.device && afterRestore->inode == before.inode
                && fileContents(fsyncRollback) == origBytes
                && !QFileInfo::exists(QFile::decodeName(backupPath.c_str()))
                && QFileInfo::exists(QFile::decodeName(outputFile.c_str()))
                && intentRow(intentId) == std::pair{State::Pending, std::optional<int>{0}},
                "Rollback fsync failure misclassified as ExternalConflict or deleted staged output");

            // Direct settle with working sync now recognizes the restored original as Unchanged.
            std::optional<ScanReadWitness> published;
            bool untouched = false;
            std::string preserved;
            require(item.publication.settle(&published, &untouched, &preserved) == PubState::Unchanged
                && !published && untouched && preserved.empty(),
                "Restored original did not settle as Unchanged once sync succeeded");
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(QTest::qWaitFor([&] {
                    return intentRow(intentId) == std::pair{State::Stale, std::optional<int>{}};
                }, 10000), "Rollback layout did not settle cleanly after fsync fault cleared");
                waitRatingIdle(runtime);
                runtime.stop();
            }
            require(sideDirs().isEmpty() && fileContents(fsyncRollback) == origBytes,
                "Rollback recovery left staging behind or altered restored source");
            owner = open(path, d::DomainOpen::ExistingPair);
        }
    }
    std::cout << "Publication rollback, displaced original recovery, terminal preservation and negative controls passed\n";
}

int qualifyRatingIntents()
{
    namespace scanner = muzaiten::scanner;
    using State = d::RatingIntentState;
    using Action = d::ChangeRatingIntent::Action;
    QTemporaryDir scratch;
    require(scratch.isValid() && qputenv("MUZAITEN_STATE_ROOT", scratch.filePath(u"profile"_s).toUtf8()),
        "Missing private rating profile");
    const auto profile = StoreGeneration::select();
    const auto generation = d::GenerationId::mint();
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    const auto &core = path.corePath();
    auto owner = open(path, d::DomainOpen::InitializePair);
    owner.reset();

    QDir directory(scratch.path());
    require(directory.mkdir(u"media"_s) && directory.mkdir(u"stages"_s), "Missing private rating fixtures");
    const QDir root(scratch.filePath(u"media"_s));
    const auto stageRoot = scratch.filePath(u"stages"_s);
    require(chmod(QFile::encodeName(stageRoot).constData(), 0700) == 0, "Missing private rating stage root");
    const auto first = media(root, u"first.flac"_s, 440);
    const auto second = media(root, u"second.flac"_s, 480);
    const auto third = media(root, u"edition.flac"_s, 520);
    const auto fourth = media(root, u"split-alias.flac"_s, 560);
    retag(first, "Same Title", "1", {});
    retag(second, "Same Title", "2", {});
    retag(third, "Same Title", "1", afterCode);
    retag(fourth, "Split Alias", "3", {});
    stamp(second, 519394100);
    const auto original = fileContents(first);
    const auto secondOriginal = fileContents(second);
    const auto thirdOriginal = fileContents(third);
    const auto fourthOriginal = fileContents(fourth);

    {
        ScanRuntime runtime(profile, generation);
        runtime.scan(root.path());
        runtime.stop();
    }
    const auto a = capture(core, root.path(), "first.flac");
    const auto b = capture(core, root.path(), "second.flac");
    const auto edition = capture(core, root.path(), "edition.flac");
    const auto splitTarget = capture(core, root.path(), "split-alias.flac");
    require(a.edition != edition.edition && a.capture.recording != edition.capture.recording
        && splitTarget.capture.recording != a.capture.recording
        && splitTarget.capture.recording != b.capture.recording
        && splitTarget.capture.recording != edition.capture.recording
        && a.capture.witness == scanPathWitness(first.toStdString()), "Rating fixtures lack independent edition or native evidence");
    std::cout << "Begin intent-only media checks" << std::endl;

    owner = open(path, d::DomainOpen::ExistingPair);
    const auto installation = take(take(d::CoreStore::open(core)).installation());
    const auto listener = installation.listener;
    const auto origin = installation.writerOrigin;
    const auto candidate = id("file");
    const auto sameAs = id("link");
    const auto independent = id("link");
    write(*owner, "rating-targets-fixture", {file(candidate),
        link(id("link"), origin, candidate, "file-of", a.capture.recording, "candidate"),
        link(sameAs, origin, a.capture.recording, "same-as", b.capture.recording),
        link(independent, origin, b.placement.handle.file, "file-of", b.capture.recording)});
    {
        const auto reader = take(d::CoreStore::open(core));
        const auto group = take(reader.canonical(d::AliasRelation::SameAs, a.capture.recording));
        require(group.members.size() == 2 && std::ranges::binary_search(group.members, b.capture.recording),
            "Fixture lacks an accepted two-recording group");
        const auto sources = take(reader.recordingSources(a.capture.recording));
        require(sources.size() == 2 && std::ranges::any_of(sources, [&](const auto &source) {
            return source.id == b.placement.handle.file && std::ranges::any_of(source.bindings, [&](const auto &binding) {
                return std::ranges::find(binding.links, independent) != binding.links.end();
            });
        }), "Fixture lacks independent accepted binding support");
    }

    const auto set = ratingCommand(core, first, id("edit"), 87);
    const auto selection = std::get<d::EditLocalRating>(set.body).selected;
    auto prior = [&](std::string_view recording) {
        return take(take(d::CoreStore::open(core)).groupedAnnotations(listener, recording, "rating/1"));
    };
    const auto activeScore = [&](const std::string &recording) {
        const std::array subject{recording};
        return take(take(d::CoreStore::open(core)).personalViews(listener, subject)).front().active.score;
    };
    denyCoreCommit = true;
    auto failed = submit<d::CoreCommandOutcome>(*owner, set);
    require(!failed && failed.error().code == d::CoreErrorCode::Storage && !denyCoreCommit,
        "Fault did not intercept Core rating commit after intent insertion");
    require(prior(selection.recording).heads.empty()
        && take(take(d::CoreStore::open(core)).ratingIntents(set.id)).empty(),
        "Failed commit leaked its rating or target intents");

    const auto kill = [&](QString phase, QByteArray marker) {
        QProcess child;
        child.start(QCoreApplication::applicationFilePath(), {u"--crash-rating"_s, QString::fromStdString(generation.text()),
            first, QString::fromStdString(set.id), phase});
        require(child.waitForFinished(20000) && child.exitStatus() == QProcess::CrashExit
            && child.readAllStandardOutput().contains(marker), "Rating fixture did not crash at the expected boundary");
    };
    owner.reset();
    kill(u"before"_s, "Rating intents inserted before commit");
    require(prior(selection.recording).heads.empty()
        && take(take(d::CoreStore::open(core)).ratingIntents(set.id)).empty(),
        "Process loss before commit leaked rating or intent rows");
    kill(u"after"_s, "Rating intents committed before acknowledgement");
    owner = open(path, d::DomainOpen::ExistingPair);
    const auto started = Clock::now();
    const auto replay = take(submit<d::CoreCommandOutcome>(*owner, set));
    const auto retryMs = ms(Clock::now() - started);
    if (!replay.replayed || replay.revisions.size() != 1 || replay.ratingTargets.size() != 3) {
        std::cerr << "rating receipt replayed=" << replay.replayed << " revisions=" << replay.revisions.size()
                  << " targets=" << replay.ratingTargets.size() << " expected files " << a.placement.handle.file
                  << ' ' << b.placement.handle.file << ' ' << candidate << std::endl;
        for (const auto &target : replay.ratingTargets)
            std::cerr << target.file << " disposition " << static_cast<unsigned>(target.state) << std::endl;
        throw std::runtime_error("Unacknowledged local rating did not replay the original intent set");
    }
    require(activeScore(selection.recording) == 87
        && prior(edition.capture.recording).heads.empty(), "Local edit lost precision or reached the same-title edition");
    const auto forFile = [&](std::string_view file, State state) {
        const auto found = std::ranges::find(replay.ratingTargets, file, &d::RatingTargetDecision::file);
        require(found != replay.ratingTargets.end() && found->state == state, "Unexpected rating target decision");
        return found->id;
    };
    const auto firstIntent = forFile(a.placement.handle.file, State::Pending);
    const auto secondIntent = forFile(b.placement.handle.file, State::Pending);
    forFile(candidate, State::Candidate);
    const auto differ = [&](d::CoreCommand command) {
        const auto rejected = submit<d::CoreCommandOutcome>(*owner, std::move(command));
        require(!rejected && rejected.error().detail == "WRITE-EDIT-REUSED", "Edit identity did not fence authority or body");
    };
    differ({set.id, d::EditAnnotation{listener, selection.recording, 123, d::RatingEdit{87}}, {}});
    differ({set.id, d::EditLocalRating{selection, 123, {0}}, {}});
    const auto genericId = id("edit");
    take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{genericId,
        d::EditAnnotation{listener, edition.capture.recording, 123, d::RatingEdit{87}}, {}}));
    const auto genericUse = ratingCommand(core, third, genericId, 87);
    differ(genericUse);
    require(take(take(d::CoreStore::open(core)).ratingIntents(genericId)).empty(), "Generic receipt granted mirror authority");

    const auto attemptFirst = id("edit"), attemptSecond = id("edit");
    const auto claim = [&](std::int64_t intent, const std::string &attempt, std::optional<std::string> previous = {}) {
        return submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{attempt, d::ChangeRatingIntent{Action::Claim, intent, previous}, {}});
    };
    take(claim(firstIntent, attemptFirst));
    take(claim(secondIntent, attemptSecond));
    const auto statuses = take(take(d::CoreStore::open(core)).ratingIntents(set.id));
    require(statuses.size() == 3 && statuses.front().target == replay.ratingTargets.front(),
        "Status did not preserve the originally chosen targets");
    require(!claim(firstIntent, id("edit")) && take(claim(firstIntent, attemptFirst)).replayed,
        "Another claim replaced ownership or same-token replay ran twice");
    owner.reset();
    {
        const auto originalRoot = qgetenv("MUZAITEN_STATE_ROOT");
        const auto clone = scratch.filePath(u"clone"_s);
        require(qputenv("MUZAITEN_STATE_ROOT", clone.toUtf8()), "Could not isolate a cloned profile");
        const auto foreign = StoreGeneration::select();
        const auto relative = u"generations/"_s + QString::fromStdString(generation.text());
        const QDir source(QDir(QString::fromStdString(profile.profile().data)).filePath(relative));
        const QDir target(QDir(QString::fromStdString(foreign.profile().data)).filePath(relative));
        require(QDir().mkpath(target.path()), "Could not create private clone directory");
        for (const auto &name : source.entryList({u"core.sqlite*"_s}, QDir::Files))
            require(QFile::copy(source.filePath(name), target.filePath(name)), "Could not copy synthetic Core into foreign profile");
        const auto foreignCore = take(d::CorePath::checked(foreign.profile(), generation));
        const auto denied = take(take(d::CoreStore::open(foreignCore)).ratingIntents(set.id));
        require(std::ranges::count_if(denied, [](const auto &row) { return row.target.state == State::Stale; }) == 2
            && !scanner::prepareCoreRatingMirror(foreignCore, firstIntent, attemptFirst, stageRoot.toStdString()),
            "Copying a local database rearmed live-installation jobs");
        require(qputenv("MUZAITEN_STATE_ROOT", originalRoot), "Could not reselect the original synthetic profile");
    }
    owner = open(path, d::DomainOpen::ExistingPair);
    {
        auto reader = take(d::CoreStore::open(core));
        const auto firstPage = take(reader.ratingIntents("", 0, 1));
        require(firstPage.size() == 1 && firstPage.front().attempt,
            "Restarted private queue lost a pending claim");
        const auto secondPage = take(reader.ratingIntents("", firstPage.front().target.id, 1));
        require(secondPage.size() == 1 && secondPage.front().attempt != firstPage.front().attempt
            && secondPage.front().target.id > firstPage.front().target.id,
            "Pending queue pagination did not return distinct claims in order");
    }
    auto prepared = scanner::prepareCoreRatingMirror(core, firstIntent, attemptFirst, stageRoot.toStdString());
    require(prepared && prepared->prepared().file.fields.rating == std::vector<std::string>{"87"}
        && prepared->claim().witness == a.capture.witness && prepared->before().nativePath == first.toStdString(),
        "Intact live installation could not prepare its restarted claim");
    auto stage = std::optional(std::move(prepared).value());
    take(scanner::checkCoreRatingStage(core, *stage));
    require(fileContents(first) == original, "Preparing a rating modified the source");

    const auto nativeSecond = QFile::encodeName(second);
    struct stat mode {};
    require(lstat(nativeSecond.constData(), &mode) == 0 && chmod(nativeSecond.constData(), 0400) == 0
        && chmod(nativeSecond.constData(), mode.st_mode & 0777) == 0, "Could not change only native ctime");
    const auto changedCtime = scanPathWitness(second.toStdString());
    require(changedCtime && changedCtime->signature == b.capture.witness->signature
        && changedCtime->device == b.capture.witness->device && changedCtime->inode == b.capture.witness->inode
        && changedCtime != b.capture.witness && !scanner::prepareCoreRatingMirror(core, secondIntent, attemptSecond, stageRoot.toStdString()),
        "A changed ctime on the same inode retained rating authorization");

    const auto replacement = scratch.filePath(u"replacement.flac"_s);
    require(QFile::copy(second, replacement), "Failed to make equal-signature replacement");
    stamp(replacement, 519394100);
    require(QFile::remove(second) && QFile::rename(replacement, second), "Failed to substitute synthetic source");
    require(scanPathWitness(second.toStdString())->signature == b.capture.witness->signature
        && !scanner::prepareCoreRatingMirror(core, secondIntent, attemptSecond, stageRoot.toStdString()),
        "A byte-identical replacement at the old size and mtime retained rating authorization");
    write(*owner, "rating-unrelated-frontier", {file(id("file"))});
    require(scanner::checkCoreRatingStage(core, *stage).has_value(),
        "An unrelated catalogue change invalidated an otherwise authorized rating stage");
    auto publication = scanner::RatingFilePublication::prepare(*stage);
    require(publication.has_value(), "Could not prepare a durable journal for the stale-claim control");
    take(await<d::CoreResult<void>>([&](auto reply) {
        take(owner->recordRatingJournal(owner->aliveToken(), stage->claim(), publication->manifest(), std::move(reply)));
    }));
    const auto clear = ratingCommand(core, first, id("edit"), {});
    take(submit<d::CoreCommandOutcome>(*owner, clear));
    const auto publish = [&] { publication->publish(); };
    if (qEnvironmentVariableIsSet("MZT_TEST_RATING_SKIP_FENCE")) publish();
    const auto refused = await<d::CoreResult<void>>([&](auto reply) {
        take(owner->fenceRatingPublication(owner->aliveToken(), stage->claim(), publish, std::move(reply)));
    });
    require(!refused && refused.error().code == d::CoreErrorCode::StaleRevision && fileContents(first) == original,
        "A superseded rating claim changed the actual source file");
    const auto settledStale = take(await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
        take(owner->settleRatingPublication(owner->aliveToken(), firstIntent, attemptFirst, State::Stale, true, {}, std::move(reply)));
    }));
    require(settledStale.cleanupNeeded && publication->cleanup(scanner::RatingFilePublication::State::Unchanged),
        "Stale publication cleanup did not remove staged output");
    take(await<d::CoreResult<void>>([&](auto reply) {
        take(owner->finishRatingCleanup(owner->aliveToken(), firstIntent, attemptFirst, std::move(reply)));
    }));
    const auto clearView = prior(selection.recording);
    require(clearView.heads.size() == 1 && clearView.heads.front().state == d::PersonalState::Cleared
        && !scanner::checkCoreRatingStage(core, *stage)
        && !scanner::prepareCoreRatingMirror(core, firstIntent, attemptFirst, stageRoot.toStdString()),
        "Clear did not make the old prepared stage and claim obsolete");
    stage.reset();
    require(QDir(stageRoot).entryList(QDir::Dirs | QDir::NoDotAndDotDot).empty(), "Disposed stage was retained");
    require(take(submit<d::CoreCommandOutcome>(*owner, set)).ratingTargets == replay.ratingTargets,
        "Retry changed the original target dispositions after clear");

    const auto zero = ratingCommand(core, first, id("edit"), 0);
    auto zeroResult = take(submit<d::CoreCommandOutcome>(*owner, zero));
    require(activeScore(selection.recording) == 0, "Zero became clear");
    const auto zeroTarget = std::ranges::find(zeroResult.ratingTargets, selection.file, &d::RatingTargetDecision::file);
    require(zeroTarget != zeroResult.ratingTargets.end() && zeroTarget->state == State::Pending,
        "Current direct rating lost its selected target");
    const auto oldToken = id("edit"), newToken = id("edit");
    take(claim(zeroTarget->id, oldToken));
    take(claim(zeroTarget->id, newToken, oldToken));
    require(!scanner::prepareCoreRatingMirror(core, zeroTarget->id, oldToken, stageRoot.toStdString()),
        "Retry did not release the original claim token");
    take(submit<d::CoreCommandOutcome>(*owner,
        d::CoreCommand{id("edit"), d::ChangeRatingIntent{Action::Cancel, zeroTarget->id, newToken}, {}}));
    require(!scanner::prepareCoreRatingMirror(core, zeroTarget->id, newToken, stageRoot.toStdString()), "Cancel retained claim authority");

    const auto forwardedEdit = id("edit");
    write(*owner, "forwarded-original-rating-key", {record(m::RecordKind::Annotation, id("annotation"),
        {{"origin", text(origin)}, {"listener", text(listener)}, {"subject", text(b.capture.recording)},
            {"kind", text("rating/1")}, {"state", text("set")}, {"value", number(50)},
            {"at", number(120)}, {"edit", text(forwardedEdit)}, {"supersedes", m::Value{m::Value::Array{}}}})});
    differ(ratingCommand(core, second, forwardedEdit, 50));
    require(take(take(d::CoreStore::open(core)).ratingIntents(forwardedEdit)).empty(),
        "Imported annotation armed a job");

    const auto splitClaim = id("edit");
    const auto another = ratingCommand(core, first, id("edit"), 35);
    const auto anotherResult = take(submit<d::CoreCommandOutcome>(*owner, another));
    require(anotherResult.revisions.size() == 2 && prior(selection.recording).logical.size() == 1,
        "Local rating did not preserve original annotation keys under the shared act");
    const auto beforeSplit = std::ranges::find(anotherResult.ratingTargets, selection.file, &d::RatingTargetDecision::file);
    require(beforeSplit != anotherResult.ratingTargets.end() && beforeSplit->state == State::NeedsApply,
        "The new rating reused the cancelled file authorization");
    const auto newSelection = std::get<d::EditLocalRating>(another.body).selected;
    take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{id("edit"),
        d::ChangeRatingIntent{Action::Apply, beforeSplit->id, {}, newSelection.version}, {}}));
    take(claim(beforeSplit->id, splitClaim));
    const auto withdrawn = id("link");
    write(*owner, "rating-split", {link(withdrawn, origin, a.capture.recording, "same-as", b.capture.recording,
        "retracted", sameAs)});
    require(!scanner::prepareCoreRatingMirror(core, beforeSplit->id, splitClaim, stageRoot.toStdString())
        && activeScore(selection.recording) == 35 && activeScore(b.capture.recording) == 35
        && take(submit<d::CoreCommandOutcome>(*owner, another)).revisions == anotherResult.revisions,
        "Split did not fence the prior stage while preserving original authored revisions");
    write(*owner, "rating-rejoin", {link(id("link"), origin, a.capture.recording, "same-as", b.capture.recording,
        "accepted", withdrawn)});
    const auto reclaimed = claim(beforeSplit->id, id("edit"), splitClaim);
    require(!reclaimed && reclaimed.error().code == d::CoreErrorCode::StaleRevision
        && activeScore(selection.recording) == 35,
        "A new recording match rearmed an old file mirror");

    // Verify EditLocalRating revalidates expectedSubject inside the write transaction when
    // two unrated aliases split between the paired read and commit.
    const auto displayedAlias = id("recording");
    const auto directAliasLink = id("link");
    write(*owner, "split-alias-fixture", {
        record(m::RecordKind::Recording, displayedAlias, {{"title", text("Split Alias Displayed")}}),
        link(directAliasLink, origin, displayedAlias, "same-as", splitTarget.capture.recording)});
    const auto splitSelection = take(take(d::CoreStore::open(core)).ratingSelection(fourth.toStdString()));
    require(splitSelection.has_value() && splitSelection->recording == splitTarget.capture.recording
        && prior(displayedAlias).heads.empty() && prior(splitTarget.capture.recording).heads.empty(),
        "Split-alias fixture did not start with two unrated aliases");
    {
        const auto emptySubject = submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{id("edit"),
            d::EditLocalRating{*splitSelection, 123, {77}, std::vector<std::string>{}, std::string{}}, {}});
        require(!emptySubject && emptySubject.error().code == d::CoreErrorCode::Rejected,
            "Empty expectedSubject was not rejected");
        const auto wrongKind = submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{id("edit"),
            d::EditLocalRating{*splitSelection, 123, {77}, std::vector<std::string>{}, id("file")}, {}});
        require(!wrongKind && wrongKind.error().code == d::CoreErrorCode::Rejected,
            "Non-recording expectedSubject was not rejected");
        const auto oversized = owner->submit({}, d::CoreCommand{id("edit"),
            d::EditLocalRating{*splitSelection, 123, {77}, std::vector<std::string>{}, std::string(129, 'a')}, {}}, {});
        require(!oversized && oversized.error().code == d::CoreErrorCode::ResourceRefused,
            "Oversized expectedSubject was not refused");
    }
    const auto directRetract = id("link");
    write(*owner, "split-alias-retract-direct", {
        link(directRetract, origin, displayedAlias, "same-as", splitTarget.capture.recording, "retracted", directAliasLink)});
    {
        const auto splitEdit = id("edit");
        const auto staleSplit = submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{splitEdit,
            d::EditLocalRating{*splitSelection, 123, {77}, std::vector<std::string>{}, displayedAlias}, {}});
        require(!staleSplit && staleSplit.error().code == d::CoreErrorCode::StaleRevision
            && prior(displayedAlias).heads.empty() && prior(splitTarget.capture.recording).heads.empty()
            && take(take(d::CoreStore::open(core)).ratingIntents(splitEdit)).empty(),
            "EditLocalRating committed across an unrated alias split");
    }
    const auto runtimeAliasLink = id("link");
    write(*owner, "split-alias-relink-runtime", {
        link(runtimeAliasLink, origin, displayedAlias, "same-as", splitTarget.capture.recording, "accepted", directRetract)});

    owner.reset();
    std::string runtimeSplitRevision;
    {
        ScanRuntime runtime(profile, generation);
        // Reproduce an alias split queued between RatingSyncService::applyIsolatedRating's
        // pinned paired read and its EditLocalRating write transaction.
        std::optional<Track> splitTrack;
        runtime.caller.post([&runtime, &splitTrack, fourth](AppCore &app) {
            app.ratingSyncService()->selectTrackForRating(fourth.toStdString(), [&runtime, &splitTrack](Track selectedTrack, std::string error) {
                muzaiten::native::postGuarded(*runtime.loop, runtime.caller.aliveToken(), [&splitTrack, selectedTrack = std::move(selectedTrack), error = std::move(error)]() mutable {
                    require(error.empty(), "Split-alias selection failed: " + error);
                    splitTrack = std::move(selectedTrack);
                });
            });
        });
        require(QTest::qWaitFor([&] { return splitTrack.has_value() && splitTrack->localFile.has_value(); }, 8000),
            "Split-alias track selection did not arrive");
        splitTrack->localCatalogue.emplace().recording = displayedAlias;

        std::optional<RatingEditAck> splitAck;
        std::optional<std::string> splitError;
        runtime.caller.post([&runtime, &splitAck, &splitError, &runtimeSplitRevision, track = *splitTrack, runtimeAliasLink](AppCore &app) {
            auto *ratings = app.ratingSyncService();
            ratings->applyIsolatedRating(track, 77, [&runtime, &splitAck](RatingEditAck reply) {
                muzaiten::native::postGuarded(*runtime.loop, runtime.caller.aliveToken(), [&splitAck, reply = std::move(reply)]() mutable {
                    splitAck = std::move(reply);
                });
            }, "test", {}, std::vector<std::string>{});
            ratings->splitRecording(runtimeAliasLink, [&runtime, &splitError, &runtimeSplitRevision](std::string revision, std::string error) {
                muzaiten::native::postGuarded(*runtime.loop, runtime.caller.aliveToken(), [&splitError, &runtimeSplitRevision,
                    revision = std::move(revision), error = std::move(error)]() mutable {
                    runtimeSplitRevision = std::move(revision);
                    splitError = std::move(error);
                });
            });
        });
        require(QTest::qWaitFor([&] { return splitAck.has_value() && splitError.has_value(); }, 10000),
            "Interleaved alias split and rating did not settle");
        require(splitError->empty() && !runtimeSplitRevision.empty(),
            "Interleaved alias split failed: " + *splitError);
        require(!splitAck->error.empty() && splitAck->error.contains("binding changed") && splitAck->edit.empty(),
            "RatingSyncService committed across an unrated alias split: " + splitAck->error);
        require(prior(displayedAlias).heads.empty() && prior(splitTarget.capture.recording).heads.empty(),
            "Interleaved alias split leaked a rating to one of the unrated recordings");

        std::optional<int> acknowledged;
        auto ackConn = runtime.host.ratingChanged.connectScoped(runtime.caller.aliveToken(),
            [&](const std::string &changed, int value, bool user) {
                if (changed == first.toStdString() && user) acknowledged = value;
            });
        runtime.caller.post([first](AppCore &app) {
            auto *ratings = app.ratingSyncService();
            ratings->selectTrackForRating(first.toStdString(), [ratings](Track selectedTrack, std::string error) {
                require(error.empty(), "Fresh rating selection failed: " + error);
                ratings->applyTrackRating(selectedTrack, 99, "test");
            });
        });
        require(QTest::qWaitFor([&] { return acknowledged.has_value(); }, 10000) && acknowledged == 99,
            "Normal isolated RuntimeHost rating did not acknowledge the committed exact value");
        require(activeScore(selection.recording) == 99, "Runtime acknowledged without the Core head");
        const auto legacyClean = await<Async::Result<bool>>([&](auto reply) {
            runtime.caller.queryValue(runtime.caller.aliveToken(), [first](AppCore &app) {
                app.ratingSyncService()->retryPending();
                app.ratingSyncService()->syncAll();
                app.ratingSyncService()->schedulePending();
                app.ratingSyncService()->applyAlbumRating("Synthetic artist", "Same Title", 100);
                return !app.database()->trackRatingSnapshot(first.toStdString()).hasUserRating
                    && app.database()->tracksWithPendingRatingWrites().empty()
                    && app.listenHistory() == nullptr
                    && app.listenHistoryPath().empty();
            }, std::move(reply));
        });
        require(legacyClean.ok() && *legacyClean.value, "Isolated rating actions entered the legacy writer");
        runtime.stop();
    }
    // Positive control and idempotency fingerprint check for expectedSubject when aliases stay joined.
    owner = open(path, d::DomainOpen::ExistingPair);
    write(*owner, "split-alias-relink-positive", {
        link(id("link"), origin, displayedAlias, "same-as", splitTarget.capture.recording, "accepted", runtimeSplitRevision)});
    {
        const auto joinedEdit = id("edit");
        const d::CoreCommand joinedCommand{joinedEdit,
            d::EditLocalRating{*splitSelection, 124, {77}, std::vector<std::string>{}, displayedAlias}, {}};
        const auto committed = take(submit<d::CoreCommandOutcome>(*owner, joinedCommand));
        require(!committed.replayed && committed.revisions.size() == 1
            && activeScore(displayedAlias) == 77 && activeScore(splitTarget.capture.recording) == 77,
            "EditLocalRating with matching expectedSubject failed while aliases remained joined");
        const auto replayed = take(submit<d::CoreCommandOutcome>(*owner, joinedCommand));
        require(replayed.replayed && replayed.revisions == committed.revisions,
            "EditLocalRating with matching expectedSubject did not replay cleanly");
        const auto mismatchedSubject = submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{joinedEdit,
            d::EditLocalRating{*splitSelection, 124, {77}, std::vector<std::string>{}, splitTarget.capture.recording}, {}});
        require(!mismatchedSubject && mismatchedSubject.error().detail == "WRITE-EDIT-REUSED",
            "Reusing command ID with a different expectedSubject was not rejected");
        const auto omittedSubject = submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{joinedEdit,
            d::EditLocalRating{*splitSelection, 124, {77}, std::vector<std::string>{}, std::nullopt}, {}});
        require(!omittedSubject && omittedSubject.error().detail == "WRITE-EDIT-REUSED",
            "Reusing command ID without expectedSubject was not rejected");
    }

    // Verify rating-intent suppression is restricted strictly to verified bridged legacy
    // surrogates unified with a managed placement at the same path; ordinary unmanaged files,
    // mismatched-path legacy files, and conflicted unmanaged bindings retain CaptureRequired /
    // BindingConflict dispositions.
    {
        const auto editionPath = QFile::encodeName(third).toStdString();
        const auto otherPath = QFile::encodeName(second).toStdString();
        const auto editionUrl = QUrl::fromLocalFile(third).toEncoded().toStdString();
        const auto otherUrl = QUrl::fromLocalFile(second).toEncoded().toStdString();
        const auto makeFileAt = [&](const std::string &fileId, const std::string &url) {
            return record(m::RecordKind::File, fileId, {{"locator", text(url)}});
        };
        const auto makeRuleLink = [&](const std::string &linkId, const std::string &from, std::string_view relation,
            const std::string &to, std::string_view rule, std::string_view cite = {}) {
            std::string_view left = from, right = to;
            if (relation == "same-as" && left > right) std::swap(left, right);
            m::Value::Array cites;
            if (!cite.empty()) cites.push_back(text(cite));
            auto body = object({{"id", text(linkId)}, {"origin", text(origin)}, {"from", text(left)},
                {"relation", text(relation)}, {"to", text(right)}, {"state", text("accepted")},
                {"rule", text(rule)}, {"at", number(2)}, {"supersedes", {m::Value::Array{}}}});
            if (!cites.empty()) m::setMember(body, "cites", {std::move(cites)});
            return d::CatalogueItem{m::RecordKind::Link, m::encodeRecord(body)};
        };
        const auto makeLegacyRowEvidence = [&](const std::string &subject, const std::string &pathStr) {
            return record(m::RecordKind::Evidence, id("evidence"), {
                {"subject", text(subject)},
                {"kind", text("org.muzaiten.library-row/1")},
                {"class", text("private")},
                {"method", text("native-bridge")},
                {"at", number(0)},
                {"origin", text(origin)},
                {"attribution", m::object()},
                {"value", object({{"table", text("library.tracks")},
                    {"columns", object({{"path", text(pathStr)}})}})},
            });
        };

        const auto ordinaryUnmanaged = id("file");
        const auto conflictedUnmanaged = id("file");
        const auto verifiedSurrogate = id("file");
        const auto verifiedLegacyRec = id("recording");
        const auto wrongPathLegacy = id("file");
        const auto wrongPathLegacyRec = id("recording");
        const auto conflictedLegacy = id("file");
        write(*owner, "unmanaged-surrogate-scoping", {
            file(ordinaryUnmanaged),
            link(id("link"), origin, ordinaryUnmanaged, "file-of", edition.capture.recording),
            file(conflictedUnmanaged),
            link(id("link"), origin, conflictedUnmanaged, "file-of", edition.capture.recording),
            link(id("link"), origin, conflictedUnmanaged, "file-of", a.capture.recording),
            record(m::RecordKind::Recording, verifiedLegacyRec, {{"title", text("Legacy Surrogate")}}),
            makeFileAt(verifiedSurrogate, editionUrl),
            makeRuleLink(id("link"), verifiedSurrogate, "file-of", verifiedLegacyRec, d::legacyBridgeRule),
            makeLegacyRowEvidence(verifiedLegacyRec, editionPath),
            makeRuleLink(id("link"), verifiedLegacyRec, "same-as", edition.capture.recording,
                d::legacyAdoptionIdentityRule, edition.capture.evidence),
            record(m::RecordKind::Recording, wrongPathLegacyRec, {{"title", text("Legacy Wrong Path")}}),
            makeFileAt(wrongPathLegacy, otherUrl),
            makeRuleLink(id("link"), wrongPathLegacy, "file-of", wrongPathLegacyRec, d::legacyBridgeRule),
            makeLegacyRowEvidence(wrongPathLegacyRec, otherPath),
            makeRuleLink(id("link"), wrongPathLegacyRec, "same-as", edition.capture.recording,
                d::legacyAdoptionIdentityRule, edition.capture.evidence),
            makeFileAt(conflictedLegacy, editionUrl),
            makeRuleLink(id("link"), conflictedLegacy, "file-of", verifiedLegacyRec, d::legacyBridgeRule),
            link(id("link"), origin, conflictedLegacy, "file-of", a.capture.recording),
        });

        const auto scopedOutcome = take(submit<d::CoreCommandOutcome>(*owner, ratingCommand(core, third, id("edit"), 64)));
        const auto findTarget = [&](const std::string &targetFile) {
            return std::ranges::find(scopedOutcome.ratingTargets, targetFile, &d::RatingTargetDecision::file);
        };
        const auto managedIt = findTarget(edition.placement.handle.file);
        require(managedIt != scopedOutcome.ratingTargets.end() && managedIt->state == State::Pending,
            "Managed edition file did not receive Pending intent");
        const auto ordinaryIt = findTarget(ordinaryUnmanaged);
        require(ordinaryIt != scopedOutcome.ratingTargets.end() && ordinaryIt->state == State::CaptureRequired,
            "Ordinary accepted-bound unmanaged file lost CaptureRequired disposition");
        const auto conflictedIt = findTarget(conflictedUnmanaged);
        require(conflictedIt != scopedOutcome.ratingTargets.end() && conflictedIt->state == State::BindingConflict,
            "Conflicted unmanaged file lost BindingConflict disposition");
        const auto wrongPathIt = findTarget(wrongPathLegacy);
        require(wrongPathIt != scopedOutcome.ratingTargets.end() && wrongPathIt->state == State::CaptureRequired,
            "Mismatched-path legacy file was erroneously exempted from CaptureRequired");
        const auto conflictedLegacyIt = findTarget(conflictedLegacy);
        require(conflictedLegacyIt != scopedOutcome.ratingTargets.end() && conflictedLegacyIt->state == State::BindingConflict,
            "Conflicted legacy surrogate lost BindingConflict disposition");
        require(findTarget(verifiedSurrogate) == scopedOutcome.ratingTargets.end(),
            "Verified unified legacy surrogate was not exempted from CaptureRequired");
    }
    owner.reset();
    require(fileContents(second) == secondOriginal && fileContents(third) == thirdOriginal
        && fileContents(fourth) == fourthOriginal,
        "Runtime edited a diverged peer or a separate edition");
    qualifyPublicationRecoveryAndRollback(QDir(scratch.path()));
    std::cout << "Rating atomicity, crash recovery, guarded stages and RuntimeHost passed; replay " << retryMs << " ms" << std::endl;
    return 0;
}

void useRatingReview(ScanRuntime &runtime, const QString &file, const QString &action, const QString &anchor = {},
    const QString &mode = {})
{
    if (!anchor.isEmpty()) {
        // Startup fills library metadata soon after readiness, and a fill can
        // replace the placement a selection holds. Finish it before selecting.
        runtime.caller.post([](AppCore &app) { app.scanService()->pumpMetadataFill(); });
        runtime.waitIdle();
        runtime.caller.post([anchor](AppCore &app) {
            app.ratingSyncService()->selectTrackForRating(anchor.toStdString(), [&app](Track track, std::string error) {
                if (!error.empty()) {
                    qWarning("Cannot select the rating fixture for playback: %s", error.c_str());
                    return;
                }
                app.player()->resetQueue({track}, 0);
                app.player()->playAt(0, false);
            });
        });
        require(QTest::qWaitFor([&] { return runtime.caller.player()->currentTrack().path == anchor.toStdString(); }, 5000),
            "The isolated player did not hold the selected recording");
    }

    const bool recordingReview = !anchor.isEmpty();
    const Track currentTrack = recordingReview ? runtime.caller.player()->currentTrack() : Track{};
    std::string recordingId;
    std::optional<std::string> splitId;
    std::vector<d::RatingReviewRow> rows;
    std::vector<d::RatingSplitChoice> splits;

    const auto fetchReview = [&]() -> QString {
        QString errorOut;
        bool done = false;
        if (recordingReview) {
            runtime.caller.post([&](AppCore &app) {
                app.ratingSyncService()->reviewRecording(currentTrack, recordingId, splitId,
                    [&](std::string id, std::vector<d::RatingReviewRow> result,
                        std::vector<d::RatingSplitChoice> options, std::string error) mutable {
                        muzaiten::native::postGuarded(*runtime.loop, runtime.caller.aliveToken(), [&, id = std::move(id), result = std::move(result),
                            options = std::move(options), error = std::move(error)]() mutable {
                            if (error.empty()) {
                                recordingId = std::move(id);
                                splits = std::move(options);
                                rows = std::move(result);
                            } else {
                                rows.clear();
                                splits.clear();
                            }
                            errorOut = QString::fromStdString(error);
                            done = true;
                        });
                    });
            });
        } else {
            runtime.caller.post([&](AppCore &app) {
                app.ratingSyncService()->review(std::nullopt,
                    [&](std::vector<d::RatingReviewRow> result, std::string error) mutable {
                        muzaiten::native::postGuarded(*runtime.loop, runtime.caller.aliveToken(), [&, result = std::move(result), error = std::move(error)]() mutable {
                            rows = error.empty() ? std::move(result) : std::vector<d::RatingReviewRow>{};
                            errorOut = QString::fromStdString(error);
                            done = true;
                        });
                    });
            });
        }
        require(QTest::qWaitFor([&] { return done; }, 5000), "Rating review query timed out");
        return errorOut;
    };

    const QString initialError = fetchReview();
    require(initialError.isEmpty(), "Rating review query failed: " + initialError.toStdString());

    if (mode == u"split"_s || mode == u"earlier"_s) {
        const bool previous = (mode == u"earlier"_s);
        std::optional<std::string> chosenLink;
        for (const auto &choice : splits) {
            if (choice.split == previous) {
                chosenLink = choice.link;
                break;
            }
        }
        require(chosenLink.has_value(), "Rating split action was not offered");
        if (previous) {
            splitId = *chosenLink;
        } else {
            QString splitError;
            bool splitDone = false;
            runtime.caller.post([&, link = *chosenLink](AppCore &app) {
                app.ratingSyncService()->splitRecording(link, [&](std::string id, std::string error) mutable {
                    muzaiten::native::postGuarded(*runtime.loop, runtime.caller.aliveToken(), [&, id = std::move(id), error = std::move(error)]() mutable {
                        if (error.empty()) splitId = std::move(id);
                        splitError = QString::fromStdString(error);
                        splitDone = true;
                    });
                });
            });
            require(QTest::qWaitFor([&] { return splitDone; }, 5000), "Rating split timed out");
            require(splitError.isEmpty(), "Rating split failed: " + splitError.toStdString());
        }
        const QString splitReviewErr = fetchReview();
        require(splitReviewErr.isEmpty(), "Split review query failed: " + splitReviewErr.toStdString());
    }

    if (action == u"No differences"_s) {
        require(rows.empty(), "A decided or externally changed file appeared as a fresh proposal");
        return;
    }

    std::optional<d::RatingReviewRow> matched;
    const auto findRow = [&]() -> bool {
        for (const auto &entry : rows) {
            const auto entryPath = QString::fromStdString(entry.path.empty() ? entry.target.file : entry.path);
            if (entryPath != file) continue;
            if (!anchor.isEmpty() && entry.binding.empty()) continue;
            if (mode == u"split"_s || mode == u"earlier"_s) {
                if (entry.intendedFields.find("RATING = 85") == std::string::npos
                    && entry.intendedFields.find("FMPS_RATING = 0.8500") == std::string::npos) continue;
            }
            matched = entry;
            return true;
        }
        return false;
    };

    if (!findRow()) {
        for (int attempt = 0; attempt < 25 && !matched; ++attempt) {
            QTest::qWait(50);
            if (fetchReview().isEmpty() && findRow()) break;
        }
    }
    if (!matched) {
        for (const auto &entry : rows) {
            std::cerr << "Rating review row " << (entry.path.empty() ? entry.target.file : entry.path)
                << " " << entry.intendedFields << '\n';
        }
        const auto describe = [](const Track &track) {
            if (!track.localFile) return std::string("no local file");
            return track.localFile->id + " version " + std::to_string(track.localFile->placementVersion);
        };
        if (!anchor.isEmpty()) {
            std::optional<Track> current;
            runtime.caller.post([anchor, &runtime, &current](AppCore &app) {
                app.ratingSyncService()->selectTrackForRating(anchor.toStdString(), [&runtime, &current](Track track, std::string) {
                    muzaiten::native::postGuarded(*runtime.loop, runtime.caller.aliveToken(), [&current, track = std::move(track)] { current = track; });
                });
            });
            (void)QTest::qWaitFor([&] { return current.has_value(); }, 5000);
            std::cerr << "Held placement " << describe(runtime.caller.player()->currentTrack())
                << ", current placement " << (current ? describe(*current) : std::string("unavailable")) << '\n';
        }
        for (const auto &notice : runtime.notices) std::cerr << "Runtime notice " << notice.toStdString() << '\n';
        throw std::runtime_error("The requested file and its captured basis were absent in review");
    }

    if (action == u"Preview"_s) return;

    const auto resolveRow = [&](bool write) -> QString {
        QString resolveError;
        bool resolveDone = false;
        runtime.caller.post([&, row = *matched, write](AppCore &app) {
            app.ratingSyncService()->resolve(row, write, [&](std::string error) {
                muzaiten::native::postGuarded(*runtime.loop, runtime.caller.aliveToken(), [&, error = std::move(error)] {
                    resolveError = QString::fromStdString(error);
                    resolveDone = true;
                });
            });
        });
        require(QTest::qWaitFor([&] { return resolveDone; }, 10000), "Rating resolve timed out");
        return resolveError;
    };

    if (action == u"Refuse stale correction"_s) {
        auto edited = fileContents(file);
        require(edited.contains("TITLE=Rating fixture"), "The unrelated fixture tag was missing");
        edited.replace("TITLE=Rating fixture", "TITLE=Edited fixture");
        QFile source(file);
        require(source.open(QIODevice::WriteOnly | QIODevice::Truncate) && source.write(edited) == edited.size(),
            "Could not edit a disposable rating fixture");
        source.close();
        const QString err = resolveRow(true);
        require(err.contains(u"no longer matches"_s),
            "An intervening unrelated tag edit was treated as correction authority");
        require(fileContents(file) == edited, "A stale correction changed the newer file");
        return;
    }

    const bool shouldApply = (action == u"Apply"_s || action == u"Apply correction"_s);
    require(shouldApply || action == u"Keep file"_s, "Unexpected rating review action: " + action.toStdString());
    const QString resolveErr = resolveRow(shouldApply);
    require(resolveErr.isEmpty(), "Rating resolve failed: " + resolveErr.toStdString());
    QTest::qWait(50);
}

std::vector<d::CatalogueItem> authority(std::string_view key, const std::string &recording,
    const std::string &origin, std::uint64_t duration);

void captureForPublication(d::DomainCoordinator &owner, const d::CorePath &path, const QString &target)
{
    const auto root = QFileInfo(target).absolutePath().toStdString();
    const auto relative = QFileInfo(target).fileName().toStdString();
    const auto reader = take(d::CoreStore::open(path));
    const auto token = take(reader.fileRoot(root)).value();
    const auto placement = take(reader.filePlacement(token.root, relative)).value();
    const auto witness = scanPathWitness(target.toStdString()).value();
    auto scan = take(submit<d::CoreCommandOutcome>(owner, d::CoreCommand{id("edit"), d::BeginFileScan{root}, {}}));
    const auto updated = take(submit<d::CoreCommandOutcome>(owner, d::CoreCommand{id("edit"),
        d::UpdateFilePlacements{*scan.fileScan, {{relative, placement.handle.version, witness.signature, true}}}, {}}));
    Track track;
    MetadataBlob::FullMetadata full;
    require(TagReader{}.readObserved(target.toStdString(), witness.signature, track, full) == witness,
        "Could not capture changed tags");
    const auto archive = MetadataBlob::encode(full);
    track.fullMetadataBlob = archive.data;
    track.fullMetadataRawSize = archive.rawSize;
    take(submit<d::CoreCommandOutcome>(owner, d::CoreCommand{id("edit"),
        d::CompleteFileCapture{{*scan.fileScan, relative, updated.filePlacements.front(), witness.signature},
            witness, muzaiten::scanner::fileTagCaptureFromTrack(track)}, {}}));
}

int publicationRuntime(int argc, char **argv)
{
    using State = d::RatingIntentState;
    checkPublicationStamps = qEnvironmentVariableIsSet("MZT_CHECK_RATING_STAMPS");
    require(qputenv("MUZAITEN_STATE_ROOT", argv[2]), "Missing private runtime profile");
    const auto profile = StoreGeneration::select();
    if (std::string_view(argv[1]) == "--rating-publication-init") {
        const auto generation = d::GenerationId::mint();
        auto owner = open(take(d::HistoryPath::checked(profile.profile(), generation)), d::DomainOpen::InitializePair);
        owner.reset();
        ScanRuntime runtime(profile, generation);
        runtime.scan(QString::fromUtf8(argv[3]));
        runtime.stop();
        std::cout << generation.text() << std::endl;
        return 0;
    }

    const auto generation = take(d::GenerationId::parse(argv[3]));
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    const std::string_view operation(argv[1]);
    if (operation == "--rating-publication-stamp") {
        auto owner = open(path, d::DomainOpen::ExistingPair);
        std::cout << take(take(d::CoreStore::open(path.corePath())).committedWriteStamp()) << std::endl;
        return 0;
    }
    if (operation == "--rating-publication-authority") {
        auto owner = open(path, d::DomainOpen::ExistingPair);
        const auto origin = take(take(d::CoreStore::open(path.corePath())).installation()).writerOrigin;
        const auto subject = m::TypeId::forAuthorityRecord(argv[4]).format();
        write(*owner, "rating-publication-authority", authority(argv[4], subject, origin, 250));
        return 0;
    }
    if (operation == "--rating-publication-capture-only") {
        auto owner = open(path, d::DomainOpen::ExistingPair);
        captureForPublication(*owner, path.corePath(), QString::fromUtf8(argv[4]));
        return 0;
    }
    if (operation == "--rating-publication-group") {
        const auto [installation, first, second, third] = [&] {
            const auto reader = take(d::CoreStore::open(path.corePath()));
            const auto selected = [&](const char *name) {
                const auto selection = take(reader.ratingSelection(name));
                require(selection.has_value(), "An independently scanned rating target is absent");
                return *selection;
            };
            return std::tuple{take(reader.installation()), selected(argv[4]), selected(argv[5]), selected(argv[6])};
        }();
        require(first.recording != second.recording && first.recording != third.recording,
            "The physical fanout fixture needs independent recordings");
        auto owner = open(path, d::DomainOpen::ExistingPair);
        const auto candidate = id("file");
        write(*owner, "rating-publication-fanout", {
            link(id("link"), installation.writerOrigin, first.recording, "same-as", second.recording),
            link(id("link"), installation.writerOrigin, first.recording, "same-as", third.recording),
            file(candidate), link(id("link"), installation.writerOrigin, candidate, "file-of", first.recording, "candidate")});
        return 0;
    }
    if (operation == "--rating-publication-pair") {
        const auto [installation, first, second] = [&] {
            const auto reader = take(d::CoreStore::open(path.corePath()));
            const auto recording = [&](const QString &file) {
                const QFileInfo name(file);
                const auto root = take(reader.fileRoot(name.absolutePath().toStdString())).value();
                const auto placement = take(reader.filePlacement(root.root, name.fileName().toStdString())).value();
                return take(reader.currentFileCapture(placement.handle.file)).value().recording;
            };
            return std::tuple{take(reader.installation()), recording(QString::fromUtf8(argv[4])),
                recording(QString::fromUtf8(argv[5]))};
        }();
        require(first != second, "The pair must have independent recording keys");
        auto owner = open(path, d::DomainOpen::ExistingPair);
        const auto revision = id("link");
        write(*owner, revision, {link(revision, installation.writerOrigin, first, "same-as", second)});
        return 0;
    }
    std::string selectedFile;
    const auto state = [&](std::string_view edit) {
        auto reader = d::CoreStore::open(path.corePath());
        if (!reader) return std::optional<State>{};
        auto rows = reader->ratingIntents(edit);
        if (!rows || rows->empty() || std::ranges::any_of(*rows,
            [](const auto &row) { return row.target.state == State::Pending; }))
            return std::optional<State>{};
        const auto selected = std::ranges::find_if(*rows, [&](const auto &row) { return row.target.file == selectedFile; });
        return std::optional((selected != rows->end() ? *selected : rows->front()).target.state);
    };
    if (argc == 7 && operation == "--rating-publication-rate") {
        const std::string_view fault(argv[6]);
        if (fault == "prepared") publicationFault = PublicationFault::Prepared;
        if (fault == "published") publicationFault = PublicationFault::Published;
        if (fault == "acknowledged") publicationFault = PublicationFault::Acknowledged;
        if (fault == "retiring") publicationFault = PublicationFault::Retiring;
    }
    ScanRuntime runtime(profile, generation);
    QElapsedTimer guiClock;
    guiClock.start();
    qint64 tickCount = 0, maximumGap = 0, previousTick = 0;
    QTimer guiPulse;
    QObject::connect(&guiPulse, &QTimer::timeout, QCoreApplication::instance(), [&] {
        const auto now = guiClock.elapsed();
        maximumGap = std::max(maximumGap, now - previousTick);
        previousTick = now;
        ++tickCount;
    });
    guiPulse.start(10);
    if (operation == "--rating-publication-rescan") {
        runtime.scan(QString::fromUtf8(argv[4]), true);
        runtime.stop();
        return 0;
    }
    if (operation == "--rating-publication-followup") {
        const auto previous = take(take(d::CoreStore::open(path.corePath())).ratingReview({}));
        const auto last = previous.empty() ? 0 : previous.front().target.id;
        useRatingReview(runtime, QString::fromUtf8(argv[5]), QString::fromUtf8(argv[7]),
            QString::fromUtf8(argv[4]), QString::fromUtf8(argv[6]));
        const auto action = std::string_view(argv[7]);
        if (action == "Apply" || action == "Apply correction" || action == "Keep file") {
            const auto target = std::string(argv[5]);
            require(QTest::qWaitFor([&] {
                const auto rows = take(take(d::CoreStore::open(path.corePath())).ratingReview({}));
                return std::ranges::any_of(rows, [&](const auto &entry) {
                    return entry.target.id > last && entry.path == target
                        && entry.target.state == (action == "Keep file" ? State::Cancelled : State::Published);
                });
            }, 15000), "The native follow-up did not complete for the selected file: " + target
                + ". Last notice: " + runtime.notice.toStdString());
            require(QTest::qWaitFor([&] {
                const auto idle = await<Async::Result<bool>>([&](auto reply) {
                    runtime.caller.queryValue(runtime.caller.aliveToken(), [](AppCore &core) {
                        return !core.ratingSyncService()->running();
                    }, std::move(reply));
                });
                return idle.ok() && *idle.value;
            }, 15000), "The follow-up file worker did not finish: " + target);
        }
        runtime.stop();
        return 0;
    }
    if (operation == "--rating-publication-stale-selection") {
        const auto file = QString::fromUtf8(argv[4]);
        const auto replacement = QString::fromUtf8(argv[5]);
        std::optional<Track> held;
        runtime.caller.post([&runtime, &held, file](AppCore &app) {
            app.ratingSyncService()->selectTrackForRating(file.toStdString(), [&runtime, &held](Track track, std::string error) {
                muzaiten::native::postGuarded(*runtime.loop, runtime.caller.aliveToken(), [&held, track = std::move(track), error = std::move(error)] {
                    require(error.empty(), error);
                    held = track;
                });
            });
        });
        require(QTest::qWaitFor([&] { return held.has_value() && held->localFile.has_value(); }, 5000),
            "The selected row had no held file");
        std::filesystem::rename(QFile::encodeName(replacement).toStdString(), QFile::encodeName(file).toStdString());
        if (std::string_view(argv[6]) == "rescan") runtime.scan(QFileInfo(file).absolutePath(), true);
        std::optional<RatingEditAck> result;
        runtime.caller.post([&runtime, &result, held](AppCore &app) {
            app.ratingSyncService()->applyIsolatedRating(*held, 99, [&runtime, &result](RatingEditAck reply) {
                muzaiten::native::postGuarded(*runtime.loop, runtime.caller.aliveToken(), [&result, reply = std::move(reply)] { result = reply; });
            });
        });
        require(QTest::qWaitFor([&] { return result.has_value(); }, 5000)
            && !result->error.empty() && result->edit.empty(), "The stale row rated the replacing file");
        runtime.stop();
        return 0;
    }
    std::string edit;
    if (operation == "--rating-publication-restart") {
        // Recovery after a restart relies on the runtime starting the rating
        // worker on its own once ready; the check posts no wake of its own.
        edit = argv[4];
    } else if (operation == "--rating-publication-review") {
        edit = argv[5];
        const auto file = QString::fromUtf8(argv[4]);
        runtime.scan(QFileInfo(file).absolutePath(), true);
        useRatingReview(runtime, file, QString::fromUtf8(argv[6]));
    } else {
        const auto file = QString::fromUtf8(argv[4]);
        const int score = QString::fromUtf8(argv[5]).toInt();
        std::optional<RatingEditAck> result;
        runtime.caller.post([&runtime, &result, file, score](AppCore &app) {
            auto *ratings = app.ratingSyncService();
            const auto acknowledge = [&runtime, &result](RatingEditAck reply) {
                muzaiten::native::postGuarded(*runtime.loop, runtime.caller.aliveToken(), [&result, reply = std::move(reply)]() mutable { result = std::move(reply); });
            };
            ratings->selectTrackForRating(file.toStdString(), [ratings, score, acknowledge](Track selected, std::string error) {
                if (!error.empty()) return acknowledge({std::move(error), {}, {}, {}, -1});
                ratings->applyIsolatedRating(selected, score, acknowledge);
            });
        });
        require(QTest::qWaitFor([&] { return result.has_value(); }, 8000), "No local rating edit acknowledgement");
        require(result->error.empty() && !result->edit.empty() && !result->recording.empty() && result->rating == score,
            "Rating action failed: " + result->error);
        edit = result->edit;
        selectedFile = result->file;
        std::cout << "edit " << edit << std::endl;
    }
    std::optional<State> terminal;
    require(QTest::qWaitFor([&] {
        terminal = state(edit);
        if (operation == "--rating-publication-review")
            return terminal && (*terminal == State::Published || *terminal == State::Cancelled);
        return terminal && *terminal != State::Pending;
    }, 20000), "File publication did not settle. Last notice: " + runtime.notice.toStdString());
    if (operation == "--rating-publication-restart") {
        // The worker is idle both before the runtime first starts it and after
        // it finishes. Recovery has run once a pass the runtime started on its
        // own, which begins with the publication journal, has completed.
        require(QTest::qWaitFor([&] {
            const auto passes = await<Async::Result<std::uint64_t>>([&](auto reply) {
                runtime.caller.queryValue(runtime.caller.aliveToken(), [](AppCore &core) {
                    return core.ratingSyncService()->publicationPasses();
                }, std::move(reply));
            });
            return passes.ok() && *passes.value > 0;
        }, 20000), "The runtime did not run the rating worker after restart. Last notice: "
            + runtime.notice.toStdString());
    }
    require(QTest::qWaitFor([&] {
        const auto idle = await<Async::Result<bool>>([&](auto reply) {
            runtime.caller.queryValue(runtime.caller.aliveToken(), [](AppCore &core) {
                return !core.ratingSyncService()->running();
            }, std::move(reply));
        });
        return idle.ok() && *idle.value;
    }, 15000), "The file worker did not finish retirement");
    guiPulse.stop();
    std::cout << "GUI timer ticks " << tickCount << ", maximum gap " << maximumGap << " ms" << std::endl;
    runtime.stop();
    std::cout << "state " << static_cast<int>(*terminal) << std::endl;
    return 0;
}

std::pair<std::uint64_t, std::uint64_t> ioBytes()
{
    std::ifstream input("/proc/self/io");
    std::string label;
    std::uint64_t value;
    std::pair<std::uint64_t, std::uint64_t> bytes{};
    while (input >> label >> value) {
        if (label == "rchar:") bytes.first = value;
        if (label == "wchar:") bytes.second = value;
    }
    return bytes;
}

int measureRatingFanout(unsigned count, unsigned unrelated)
{
    QTemporaryDir scratch;
    require(scratch.isValid() && qputenv("MUZAITEN_STATE_ROOT", scratch.filePath(u"profile"_s).toUtf8()),
        "Missing private rating measure profile");
    const auto profile = StoreGeneration::select();
    const auto generation = d::GenerationId::mint();
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    const auto &core = path.corePath();
    auto owner = open(path, d::DomainOpen::InitializePair);
    owner.reset();
    require(QDir(scratch.path()).mkdir(u"audio"_s), "Missing private measure media directory");
    const QDir root(scratch.filePath(u"audio"_s));
    const auto first = media(root, u"seed.flac"_s);
    retag(first, "Fanout fixture", "1", beforeCode);
    for (unsigned i = 1; i < count; ++i)
        require(QFile::copy(first, root.filePath(QString::number(i) + u".flac"_s)), "Could not clone measure audio");

    double steadyMs = 0;
    std::uint64_t steadySql = 0;
    std::pair<std::uint64_t, std::uint64_t> steadyIo;
    {
        ScanRuntime runtime(profile, generation);
        runtime.scan(root.path());
        capturesWritten = placementWrites = ratingSql = 0;
        measureRatingSql = true;
        const auto before = ioBytes();
        const auto start = Clock::now();
        const auto steady = runtime.scan(root.path());
        steadyMs = ms(Clock::now() - start);
        const auto after = ioBytes();
        steadyIo = {after.first - before.first, after.second - before.second};
        measureRatingSql = false;
        steadySql = ratingSql;
        require(steady.skipped == count && !capturesWritten && !placementWrites, "Steady scan rewrote a settled capture");
        runtime.stop();
    }

    const auto set = ratingCommand(core, first, id("edit"), 87);
    const auto selected = std::get<d::EditLocalRating>(set.body).selected;
    std::vector<d::CatalogueItem> seed;
    owner = open(path, d::DomainOpen::ExistingPair);
    {
        const auto reader = take(d::CoreStore::open(core));
        const auto install = take(reader.installation());
        const auto token = take(reader.fileRoot(root.path().toStdString()));
        for (const auto &file : take(reader.filePlacements(token->root, "", d::maxFilePlacementPage))) {
            const auto capture = take(reader.currentFileCapture(file.handle.file));
            if (capture->recording != selected.recording)
                seed.push_back(link(id("link"), install.writerOrigin, selected.recording, "same-as", capture->recording));
        }
    }
    for (unsigned i = 0; i < unrelated; ++i)
        seed.push_back(record(m::RecordKind::Recording, id("recording"), {{"title", text("Other")}}));
    if (!seed.empty()) write(*owner, "rating-fanout-measure", std::move(seed));
    const auto measure = [&](std::string_view operation) {
        ratingSql = 0;
        measureRatingSql = true;
        const auto rss = resident();
        const auto before = ioBytes();
        const auto start = Clock::now();
        auto outcome = take(submit<d::CoreCommandOutcome>(*owner, set));
        const auto elapsed = ms(Clock::now() - start);
        const auto after = ioBytes();
        measureRatingSql = false;
        std::cout << operation << " files=" << count << " unrelated=" << unrelated
                  << " sql=" << ratingSql << " ms=" << elapsed << " rss-before/after=" << rss << '/' << resident()
                  << " read/written=" << after.first - before.first << '/' << after.second - before.second << '\n';
        return outcome;
    };
    const auto issued = measure("write");
    const auto replay = measure("retry");
    require(issued.ratingTargets.size() == count && replay.replayed && replay.ratingTargets == issued.ratingTargets,
        "Fanout measure did not replay held real-file target decisions");
    std::cout << "steady files=" << count << " sql=" << steadySql << " ms=" << steadyMs
              << " read/written=" << steadyIo.first << '/' << steadyIo.second << " capture/placement writes=0/0\n";
    return 0;
}

int ratingMigration(char **argv)
{
    require(qputenv("MUZAITEN_STATE_ROOT", argv[2]), "Missing isolated migration profile");
    const auto profile = StoreGeneration::select();
    const auto generation = take(d::GenerationId::parse(argv[3]));
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    const auto &core = path.corePath();
    const QString mediaPath = QString::fromUtf8(argv[4]);
    const QDir root(QFileInfo(mediaPath).absolutePath());
    const auto name = QFileInfo(mediaPath).fileName().toStdString();
    const auto old = [&] {
        auto reader = take(d::CoreStore::open(core));
        const auto token = take(reader.fileRoot(root.path().toStdString()));
        require(token.has_value(), "Missing genuine schema-10 root");
        const auto file = take(reader.filePlacement(token->root, name));
        require(file.has_value(), "Missing genuine schema-10 placement");
        const auto capture = take(reader.currentFileCapture(file->handle.file));
        require(capture.has_value(), "Missing genuine schema-10 capture");
        return *capture;
    }();
    require(!old.witness && old.ratingObservation()->value == 85,
        "Previous capture did not retain its exact FLAC fields without a native witness");
    auto owner = open(path, d::DomainOpen::ExistingPair);
    const auto edit = ratingCommand(core, mediaPath, id("edit"), 87);
    const auto result = take(submit<d::CoreCommandOutcome>(*owner, edit));
    require(result.ratingTargets.size() == 1 && result.ratingTargets.front().state == d::RatingIntentState::CaptureRequired,
        "Schema upgrade manufactured native rating write authority");
    owner.reset();
    {
        ScanRuntime run(profile, generation);
        run.scan(root.path(), true);
        run.stop();
    }
    auto reader = take(d::CoreStore::open(core));
    const auto file = std::get<d::EditLocalRating>(edit.body).selected.file;
    const auto verified = take(reader.currentFileCapture(file));
    require(verified && verified->version > old.version && verified->witness == scanPathWitness(mediaPath.toStdString())
        && verified->evidence == old.evidence && verified->archive == old.archive,
        "Equal-tag reread failed to append the native witness without replacing old evidence");
    require(take(reader.ratingIntents(edit.id)).front().target.state == d::RatingIntentState::CaptureRequired,
        "A reread rearmed an old decision");
    std::cout << "Populated previous capture upgraded and reread without rearming a job\n";
    return 0;
}

int seedHistoricalFile(const QString &path)
{
    using enum m::RecordKind;
    const auto pair = StoreGeneration::process().selectedHistory();
    require(bool(pair), "The historical file fixture needs a selected pair");
    auto owner = open(*pair, d::DomainOpen::ExistingPair);
    const auto origin = take(take(d::CoreStore::open(pair->corePath())).installation()).writerOrigin;
    const auto recording = id("recording");
    const auto fileId = id("file");
    const auto witness = scanPathWitness(QFile::encodeName(path).toStdString());
    require(bool(witness), "Missing synthetic media");
    auto columns = object({{"path", text(path.toStdString())}, {"title", text("Historical copy")},
        {"file_size", number(witness->signature.size)}, {"file_mtime", number(witness->signature.mtimeSeconds)},
        {"metadata_scanned", number(1)}, {"missing", number(0)}});
    write(*owner, "historical-file", {record(Recording, recording),
        record(File, fileId, {{"locator", text(QUrl::fromLocalFile(path).toEncoded().toStdString())}}),
        link(id("link"), origin, fileId, "file-of", recording),
        record(Evidence, id("evidence"), {{"subject", text(recording)}, {"origin", text(origin)},
            {"kind", text("org.muzaiten.library-row/1")}, {"at", number(1)}, {"method", text("native-bridge")},
            {"class", text("private")}, {"attribution", m::object()},
            {"value", object({{"table", text("library.tracks")}, {"columns", std::move(columns)}})}})});
    unsigned rows = 0;
    const auto reader = take(d::CoreStore::open(pair->corePath()));
    take(reader.visitBridgedLocalFiles([&](auto file, auto, auto target, const auto &) {
        if (file == fileId && target == recording) ++rows;
    }));
    require(rows == 1, "The historical catalogue row did not reach the selected reader");
    return 0;
}

int retainedAnalysis(const QString &path)
{
    const auto stores = StoreGeneration::process();
    require(bool(stores.selectedHistory()), "The selected fixture needs a Core and History pair");
    QElapsedTimer timer;
    timer.start();
    const RadioWorkerStores worker({stores.library(false),
        stores.features(false), {}, true, stores.selectedHistory()});
    require(worker.isOpen(), worker.error());
    const auto sources = worker.sources();
    TrackScorer::Candidate candidate;
    candidate.path = path.toStdString();
    sources.attachFeatures(candidate);
    const auto neighbors = sources.neighborCandidatePaths({candidate.path});
    const auto embeddings = sources.embeddingsForSession({}, {candidate});
    const auto *analysis = sources.features();
    QJsonArray vector, matches;
    bool acceptedOutsideTopK = false;
    if (const auto it = embeddings.find(candidate.contentGroupId); it != embeddings.end()) {
        for (const auto value : it->second) vector.append(value);
    }
    if (analysis) {
        for (const auto &[group, cosine] : analysis->neighborsOfGroup(candidate.contentGroupId, 100))
            matches.append(QJsonArray{static_cast<qint64>(group), cosine});
        acceptedOutsideTopK = !analysis->neighborsOfGroup(candidate.contentGroupId, 101).empty();
    }
    struct rusage usage {};
    getrusage(RUSAGE_SELF, &usage);
    const auto model = analysis ? analysis->activeSemanticGeneration() : FeatureStore::SemanticGeneration{};
    QJsonArray neighborPathsJson;
    for (const auto &np : neighbors) neighborPathsJson.append(QString::fromStdString(np));
    const QJsonObject result{{"group", static_cast<qint64>(candidate.contentGroupId)}, {"energy", candidate.energy},
        {"tempo", candidate.tempoBpm}, {"vector", vector}, {"neighbors", matches},
        {"neighborPaths", neighborPathsJson}, {"checkpoint", QString::fromStdString(model.checkpointSha256)},
        {"capability", QString::fromStdString(model.capability)}, {"model", QString::fromStdString(model.model)},
        {"featureRevision", QString::fromStdString(model.featureRevision)},
        {"dimension", model.vectorDimension}, {"acceptedOutsideTopK", acceptedOutsideTopK},
        {"elapsedMs", static_cast<double>(timer.nsecsElapsed()) / 1.0e6}, {"peakRssKiB", qint64(usage.ru_maxrss)}};
    std::cout << QJsonDocument(result).toJson(QJsonDocument::Compact).toStdString() << '\n';
    return 0;
}

int holdAnalysisWriter()
{
    const auto stores = StoreGeneration::process();
    QLockFile lock(QString::fromStdString(FeatureStoreLock::lockPath(stores.features(false))));
    require(lock.tryLock(0), "The fixture could not acquire the analyzer writer lock");
    std::cout << "locked" << std::endl;
    std::string response;
    std::getline(std::cin, response);
    return 0;
}

int scanExternal(char **argv)
{
    require(qputenv("MUZAITEN_STATE_ROOT", argv[2]), "Missing isolated process profile");
    ScanRuntime run(StoreGeneration::select(), take(d::GenerationId::parse(argv[3])));
    require(run.scan(QString::fromUtf8(argv[4])).indexed == QByteArray(argv[5]).toLongLong(),
        "External threaded caller did not commit the expected captures");
    run.stop();
    return 0;
}

void creditAndSlotCorrections(const StoreGeneration &profile, const d::HistoryPath &path,
    const d::GenerationId &generation, const QDir &scratch)
{
    const auto &core = path.corePath();
    require(scratch.mkdir(u"credits"_s), "Could not create credit fixture directory");
    const QDir root(scratch.filePath(u"credits"_s));
    const auto a = media(root, u"change.flac"_s);
    const auto b = media(root, u"independent.flac"_s);
    retagCredits(a, "1", {"Beech", "Cedar"}, "Beech & Cedar", 120000000);
    retag(b, "1", "1", beforeCode);
    Captured initial, independent;
    {
        ScanRuntime run(profile, generation);
        run.scan(root.path());
        initial = capture(core, root.path(), "change.flac");
        independent = capture(core, root.path(), "independent.flac");
        run.stop();
    }
    const auto oldCredits = capturedCredits(core, initial, initial.capture.recording);
    require(oldCredits.size() == 2 && oldCredits[0].first == "Beech" && oldCredits[1].first == "Cedar"
        && oldCredits[0].second != oldCredits[1].second, "Original ordered artist assignments are not distinct");
    const auto albumArtist = capturedCredit(core, initial, initial.edition);
    require(albumArtist != oldCredits[0].second && albumArtist != oldCredits[1].second, "Credit roles share identities");

    const auto external = id("link");
    std::vector<std::string> priorIndependent;
    {
        auto owner = open(path, d::DomainOpen::ExistingPair);
        auto coreReader = take(d::CoreStore::open(core));
        const auto origin = take(coreReader.installation()).writerOrigin;
        priorIndependent = take(coreReader.linkHeads(slotKey(independent))).heads.ids;
        require(priorIndependent.size() == 1, "Missing independently supported slot's scanner head");
        auto other = link(external, origin, independent.placement.handle.file, "file-of", *independent.capture.track);
        auto body = m::decodeRecord(other.body);
        const auto owned = m::decodeRecord(take(coreReader.find(priorIndependent.front()))->body);
        m::setMember(body, "at", number(*m::get<std::uint64_t>(m::member(owned, "at"))));
        m::setMember(body, "rule", text("local-file-slot/1"));
        other.body = m::encodeRecord(body);
        write(*owner, "same-origin-independent-credit-slot", {std::move(other)});
    }
    priorIndependent.push_back(external);
    std::ranges::sort(priorIndependent);
    const auto oldHeads = take(take(d::CoreStore::open(core)).linkHeads(slotKey(initial))).heads.ids;
    require(oldHeads.size() == 1, "Expected an original slot assertion");
    retagCredits(a, "3", {"Cedar", "Beech"}, "Cedar & Beech", 250000000);
    retag(b, "3", "3", beforeCode);
    stamp(b, 250000000);
    QProcess next;
    next.start(QCoreApplication::applicationFilePath(), {u"--scan-external"_s,
        QString::fromStdString(profile.profile().root),
        QString::fromStdString(generation.text()), root.path(), u"2"_s});
    const bool completed = next.waitForFinished(30000);
    require(completed && next.exitStatus() == QProcess::NormalExit && next.exitCode() == 0,
        "Retags did not reach a fresh threaded process (exit " + std::to_string(next.exitCode())
        + "): " + next.readAllStandardError().toStdString());

    Captured moved;
    std::string withdrawal;
    {
        ScanRuntime run(profile, generation);
        moved = capture(core, root.path(), "change.flac");
        const auto newCredits = capturedCredits(core, moved, moved.capture.recording);
        require(newCredits == Credits{oldCredits[1], oldCredits[0]}, "Credit reorder transferred an artist identity");
        require(capturedCredits(core, initial, initial.capture.recording) == oldCredits
            && moved.capture.recording == initial.capture.recording
            && capturedCredit(core, moved, moved.edition) == albumArtist,
            "A reordered credit lost historical evidence, recording identity or album-artist identity");
        require(moved.capture.track != initial.capture.track, "Affirmative drift did not select a new slot");
        expect(lookup(run.caller, localWindow(initial, moved), {}, {}).decisions, 0, rt::SourceReason::Unavailable, "");
        expect(lookup(run.caller, localWindow(initial, moved), {}, {}).decisions, 2,
            rt::SourceReason::Original, moved.placement.handle.file);
        const auto reader = take(d::CoreStore::open(core));
        const auto old = take(reader.linkHeads(slotKey(initial)));
        require(old.state == m::LinkState::Inactive && old.heads.ids.size() == 1 && old.heads.ids != oldHeads
            && take(reader.find(oldHeads.front())), "Native Core left the obsolete scanner slot accepted");
        withdrawal = old.heads.ids.front();
        require(take(reader.linkHeads(slotKey(moved))).state == m::LinkState::Accepted,
            "Native Core did not accept the new scanner slot");
        for (const auto &source : take(reader.recordingSources(moved.capture.recording))) {
            require(std::ranges::none_of(source.bindings, [&](const auto &binding) { return binding.release == initial.edition; }),
                "Native accepted sources still offer the old pinned edition");
        }
        const auto kept = take(reader.linkHeads(slotKey(independent)));
        require(kept.state == m::LinkState::Accepted && kept.heads.ids == priorIndependent,
            "Withdrawal disturbed independent accepted support on the same key");
        auto changedIndependent = capture(core, root.path(), "independent.flac");
        expect(lookup(run.caller, localWindow(independent, changedIndependent), {}, {}).decisions, 0,
            rt::SourceReason::Original, independent.placement.handle.file);
        auto history = take(reader.linkHeads({*initial.capture.track, "plays-recording",
            d::EntityTarget{initial.capture.recording}})).heads.ids;
        require(history.size() == 1, "Retraction removed the old track's recording witness");
        history.push_back(withdrawal);
        qualifiesSharing(core, moved, scratch, "slot-drift", history);
        qualifiesSharing(core, changedIndependent, scratch, "slot-independent", kept.heads.ids);
        run.stop();
    }
    {
        auto owner = open(path, d::DomainOpen::ExistingPair);
        const auto reader = take(d::CoreStore::open(core));
        const auto origin = take(reader.installation()).writerOrigin;
        write(*owner, "withdraw-independent-slot-support", {
            link(id("link"), origin, independent.placement.handle.file, "file-of", *independent.capture.track,
                "retracted", external)});
    }
    {
        ScanRuntime run(profile, generation);
        expect(lookup(run.caller, localWindow(initial, moved), {}, {}).decisions, 0, rt::SourceReason::Unavailable, "");
        retagCredits(a, "", {"Ash", "Cedar", "Beech"}, "Ash & Cedar & Beech", 400000000);
        const auto prior = capture(core, root.path(), "independent.flac");
        stamp(b, 400000000);
        require(run.scan(root.path()).indexed == 2, "Both files must receive a verified tag read");
        require(capture(core, root.path(), "independent.flac").capture.evidence == prior.capture.evidence,
            "Identical tags created new file evidence while settling a deferred slot");
        require(take(take(d::CoreStore::open(core)).linkHeads(slotKey(independent))).state == m::LinkState::Inactive,
            "A resolved deferral left an obsolete scanner acceptance");
        const auto inserted = capture(core, root.path(), "change.flac");
        const auto credits = capturedCredits(core, inserted, inserted.capture.recording);
        require(credits.size() == 3 && credits[0].first == "Ash" && credits[0].second != oldCredits[0].second
            && credits[0].second != oldCredits[1].second && credits[1] == oldCredits[1] && credits[2] == oldCredits[0],
            "Insertion disturbed retained artist IDs");
        require(inserted.capture.track == moved.capture.track, "Missing position metadata negated an affirmative slot");
        retagCredits(a, "1", {"Cedar"}, "Cedar", 510000000, beforeCode);
        run.scan(root.path());
        const auto returned = capture(core, root.path(), "change.flac");
        require(returned.capture.track == initial.capture.track
            && capturedCredits(core, returned, returned.capture.recording) == Credits{oldCredits[1]},
            "Deletion or re-established slot changed verified IDs");
        {
            const auto reader = take(d::CoreStore::open(core));
            const auto heads = take(reader.linkHeads(slotKey(initial)));
            require(heads.state == m::LinkState::Accepted && heads.heads.ids.size() == 1
                && heads.heads.ids.front() != oldHeads.front(), "Re-establishing the original slot left competing heads");
            const auto revived = m::decodeRecord(take(reader.find(heads.heads.ids.front()))->body);
            const auto &parents = m::items(m::member(revived, "supersedes"));
            require(parents.size() == 1 && m::asText(parents.front()) == withdrawal,
                "Re-established slot did not supersede its owned withdrawal");
            require(take(reader.linkHeads(slotKey(moved))).state == m::LinkState::Inactive, "Return retained the moved slot");
        }
        retagCredits(a, "1", {"Cedar Edited"}, "Cedar Edited", 630000000, beforeCode);
        run.scan(root.path());
        const auto corrected = capture(core, root.path(), "change.flac");
        require(capturedCredit(core, corrected, corrected.capture.recording) == oldCredits[1].second,
            "A uniquely identified name correction lost its artist ID");
        retagCredits(a, "1", {"Cedar Edited"}, "Cedar Edited", 710000000, afterCode);
        run.scan(root.path());
        const auto contradictory = capture(core, root.path(), "change.flac");
        require(capturedCredit(core, contradictory, contradictory.capture.recording) != oldCredits[1].second
            && capturedCredit(core, returned, returned.capture.recording) == oldCredits[1].second,
            "A contradictory identifier reused an artist or modified historical evidence");
        retagCredits(a, "1", {"Cedar Edited", "Cedar Edited"}, "Cedar Edited & Cedar Edited", 810000000);
        run.scan(root.path());
        const auto duplicate = capture(core, root.path(), "change.flac");
        const auto anonymous = capturedCredits(core, duplicate, duplicate.capture.recording);
        require(anonymous.size() == 2 && anonymous[0].second != anonymous[1].second
            && anonymous[0].second != capturedCredit(core, contradictory, contradictory.capture.recording)
            && anonymous[1].second != capturedCredit(core, contradictory, contradictory.capture.recording),
            "Ambiguous duplicates inherited a previously identified credit");
        run.stop();
    }

    // Repeated ordinary scans must not clear a track file-of conflict by treating a
    // scanner ancestor or a non-deferring retraction as withdrawn independent support.
    {
        require(scratch.mkdir(u"slot-conflict"_s), "Could not create slot-conflict fixture directory");
        const QDir conflictRoot(scratch.filePath(u"slot-conflict"_s));
        const auto ancestorFile = media(conflictRoot, u"ancestor-conflict.flac"_s);
        const auto preExistingFile = media(conflictRoot, u"preexisting-conflict.flac"_s);
        const auto setDisc = [](const QString &filePath, const char *title, const char *disc) {
            TagLib::FileRef ref(QFile::encodeName(filePath).constData(), false);
            require(!ref.isNull(), "Could not open slot-conflict fixture");
            TagLib::PropertyMap props;
            props.insert("TITLE", TagLib::String(title));
            props.insert("ALBUM", TagLib::String("Slot Conflict Album"));
            props.insert("DISCNUMBER", TagLib::String(disc));
            props.insert("TRACKNUMBER", TagLib::String("1"));
            require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                "Could not write slot-conflict fixture tags");
        };
        setDisc(ancestorFile, "Ancestor Conflict", "1");
        setDisc(preExistingFile, "Preexisting Conflict", "1");

        Captured ancDisc1, preDisc1;
        std::string origScannerHead;
        {
            ScanRuntime run(profile, generation);
            run.scan(conflictRoot.path());
            ancDisc1 = capture(core, conflictRoot.path(), "ancestor-conflict.flac");
            preDisc1 = capture(core, conflictRoot.path(), "preexisting-conflict.flac");
            const auto s1Heads = take(take(d::CoreStore::open(core)).linkHeads(slotKey(ancDisc1)));
            require(s1Heads.state == m::LinkState::Accepted && s1Heads.heads.ids.size() == 1,
                "Expected single initial scanner acceptance on disc 1");
            origScannerHead = s1Heads.heads.ids.front();

            // Bounce disc 1 -> disc 2 -> disc 1 so the scanner holds a fresh accepted revision S3
            // descended from its original acceptance S1.
            setDisc(ancestorFile, "Ancestor Conflict", "2");
            run.scan(conflictRoot.path(), true);
            require(take(take(d::CoreStore::open(core)).linkHeads(slotKey(ancDisc1))).state == m::LinkState::Inactive,
                "Expected disc 1 slot to become Inactive after disc 2 scan");
            setDisc(ancestorFile, "Ancestor Conflict", "1");
            run.scan(conflictRoot.path(), true);
            const auto s3Heads = take(take(d::CoreStore::open(core)).linkHeads(slotKey(ancDisc1)));
            require(s3Heads.state == m::LinkState::Accepted && s3Heads.heads.ids.size() == 1
                && s3Heads.heads.ids.front() != origScannerHead,
                "Expected revived scanner head S3 distinct from original acceptance S1");
            run.stop();
        }

        std::vector<std::string> expectedAncHeads, expectedPreHeads;
        {
            auto owner = open(path, d::DomainOpen::ExistingPair);
            const auto origin = take(take(d::CoreStore::open(core)).installation()).writerOrigin;
            // Independently retract the original scanner acceptance S1 (producing Conflicted {S3, R_ext}).
            write(*owner, "retract-scanner-ancestor-s1", {
                link(id("link"), origin, ancDisc1.placement.handle.file, "file-of", *ancDisc1.capture.track,
                    "retracted", origScannerHead)});
            // Independently accept and withdraw E1 while the file is still on disc 1 (never deferred S1).
            const auto e1 = id("link");
            write(*owner, "preexisting-independent-conflict", {
                link(e1, origin, preDisc1.placement.handle.file, "file-of", *preDisc1.capture.track, "accepted"),
                link(id("link"), origin, preDisc1.placement.handle.file, "file-of", *preDisc1.capture.track,
                    "retracted", e1)});
            const auto ancCheck = take(take(d::CoreStore::open(core)).linkHeads(slotKey(ancDisc1)));
            const auto preCheck = take(take(d::CoreStore::open(core)).linkHeads(slotKey(preDisc1)));
            require(ancCheck.state == m::LinkState::Conflicted && ancCheck.heads.ids.size() == 2,
                "Independent retraction of scanner ancestor S1 did not project Conflicted (4)");
            require(preCheck.state == m::LinkState::Conflicted && preCheck.heads.ids.size() == 2,
                "Pre-existing independent acceptance withdrawal did not project Conflicted (4)");
            expectedAncHeads = ancCheck.heads.ids;
            expectedPreHeads = preCheck.heads.ids;
        }

        // Move both files to disc 2 with no rating journal and run three identical scans.
        setDisc(ancestorFile, "Ancestor Conflict", "2");
        setDisc(preExistingFile, "Preexisting Conflict", "2");
        {
            ScanRuntime run(profile, generation);
            for (int pass = 1; pass <= 3; ++pass) {
                if (pass > 1) {
                    stamp(ancestorFile, 100000000 * pass);
                    stamp(preExistingFile, 100000000 * pass);
                }
                run.scan(conflictRoot.path(), pass > 1);
                const auto reader = take(d::CoreStore::open(core));
                const auto ancAfter = take(reader.linkHeads(slotKey(ancDisc1)));
                const auto preAfter = take(reader.linkHeads(slotKey(preDisc1)));
                require(ancAfter.state == m::LinkState::Conflicted && ancAfter.heads.ids == expectedAncHeads,
                    "Repeated ordinary scan cleared scanner-ancestor track conflict on pass " + std::to_string(pass));
                require(preAfter.state == m::LinkState::Conflicted && preAfter.heads.ids == expectedPreHeads,
                    "Repeated ordinary scan cleared non-deferring track conflict on pass " + std::to_string(pass));
            }
            run.stop();
        }

        // Reaffirming a withdrawal along the disjoint independent branch (R2 -> R1 -> B) must
        // release the previously deferred obsolete scanner slot to Inactive (0) and allow native
        // rating edits, while scanner-ancestor retractions and unrecorded support remain Conflicted.
        const auto reaffirmedFile = media(conflictRoot, u"reaffirmed-withdrawal.flac"_s);
        {
            TagLib::FileRef ref(QFile::encodeName(reaffirmedFile).constData(), false);
            require(!ref.isNull(), "Could not open reaffirmed-withdrawal fixture");
            TagLib::PropertyMap props;
            props.insert("TITLE", TagLib::String("Reaffirmed Withdrawal"));
            props.insert("ALBUM", TagLib::String("Slot Conflict Album"));
            props.insert("DISCNUMBER", TagLib::String("1"));
            props.insert("TRACKNUMBER", TagLib::String("1"));
            props.insert("RATING", TagLib::String("85"));
            props.insert("FMPS_RATING", TagLib::String("0.85"));
            require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                "Could not write reaffirmed-withdrawal disc 1 tags");
        }
        Captured reaffirmedDisc1;
        {
            ScanRuntime run(profile, generation);
            run.scan(conflictRoot.path());
            reaffirmedDisc1 = capture(core, conflictRoot.path(), "reaffirmed-withdrawal.flac");
            run.stop();
        }
        const auto blockerId = id("link");
        {
            auto owner = open(path, d::DomainOpen::ExistingPair);
            const auto origin = take(take(d::CoreStore::open(core)).installation()).writerOrigin;
            write(*owner, "independent-accepted-blocker", {
                link(blockerId, origin, reaffirmedDisc1.placement.handle.file, "file-of",
                    *reaffirmedDisc1.capture.track, "accepted")});
            const auto supported = take(take(d::CoreStore::open(core)).linkHeads(slotKey(reaffirmedDisc1)));
            require(supported.state == m::LinkState::Accepted && supported.heads.ids.size() == 2,
                "Expected Accepted key with scanner and independent heads before disc 2 move");
        }
        {
            TagLib::FileRef ref(QFile::encodeName(reaffirmedFile).constData(), false);
            require(!ref.isNull(), "Could not retag reaffirmed-withdrawal fixture to disc 2");
            auto props = ref.file()->properties();
            props.replace("DISCNUMBER", TagLib::StringList("2"));
            require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                "Could not save reaffirmed-withdrawal disc 2 tags");
        }
        {
            ScanRuntime run(profile, generation);
            run.scan(conflictRoot.path(), true);
            const auto deferredHeads = take(take(d::CoreStore::open(core)).linkHeads(slotKey(reaffirmedDisc1)));
            require(deferredHeads.state == m::LinkState::Accepted && deferredHeads.heads.ids.size() == 2,
                "Expected disc 1 slot to stay deferred while independent blocker is accepted");
            run.stop();
        }
        {
            auto owner = open(path, d::DomainOpen::ExistingPair);
            const auto origin = take(take(d::CoreStore::open(core)).installation()).writerOrigin;
            const auto firstRetraction = id("link");
            const auto secondRetraction = id("link");
            write(*owner, "retract-independent-blocker", {
                link(firstRetraction, origin, reaffirmedDisc1.placement.handle.file, "file-of",
                    *reaffirmedDisc1.capture.track, "retracted", blockerId)});
            write(*owner, "reaffirm-independent-withdrawal", {
                link(secondRetraction, origin, reaffirmedDisc1.placement.handle.file, "file-of",
                    *reaffirmedDisc1.capture.track, "retracted", firstRetraction)});
            const auto conflicted = take(take(d::CoreStore::open(core)).linkHeads(slotKey(reaffirmedDisc1)));
            require(conflicted.state == m::LinkState::Conflicted && conflicted.heads.ids.size() == 2,
                "Reaffirmed withdrawal did not produce expected transient Conflicted state before scan");
        }
        {
            ScanRuntime run(profile, generation);
            run.scan(conflictRoot.path(), true);
            const auto resolved = take(take(d::CoreStore::open(core)).linkHeads(slotKey(reaffirmedDisc1)));
            require(resolved.state == m::LinkState::Inactive,
                "Identical scan failed to retire deferred slot after reaffirmed independent withdrawal");
            const auto [editId, ratingState] = rateThroughRuntime(run, core, reaffirmedFile, 91);
            require(!editId.empty() && ratingState == d::RatingIntentState::Published,
                "Native rating failed after reaffirmed independent withdrawal cleared obsolete slot");
            TagLib::FileRef ref(QFile::encodeName(reaffirmedFile).constData(), false);
            require(!ref.isNull() && ref.file()->properties().value("RATING") == TagLib::StringList("91"),
                "Native rating did not persist RATING=91 after reaffirmed independent withdrawal");
            run.stop();
        }
    }
}

void setting(ScanRuntime &runtime, QString key, QString value)
{
    const auto outcome = await<Async::Result<bool>>([&](auto reply) {
        runtime.caller.queryValue(runtime.caller.aliveToken(), [key, value](AppCore &core) {
            return core.database()->setSetting(key.toStdString(), value.toStdString());
        }, std::move(reply));
    });
    require(outcome.ok() && *outcome.value, "Could not configure the selected scanner binding rule");
}

std::string recordingKey(const QByteArray &number)
{
    return "musicbrainz-recording:" + number.toStdString();
}

m::Value arrayOf(auto... values)
{
    m::Value::Array result;
    (result.push_back(std::move(values)), ...);
    return {std::move(result)};
}

std::vector<d::CatalogueItem> authority(std::string_view key, const std::string &recording, const std::string &origin,
    std::uint64_t duration)
{
    using enum m::RecordKind;
    const auto resolved = id("evidence");
    const auto observed = id("evidence");
    const auto evidence = [&](const std::string &witness, std::string_view kind, m::Value value) {
        return record(Evidence, witness, {{"subject", text(recording)}, {"origin", text(origin)},
            {"kind", text(kind)}, {"value", std::move(value)}, {"at", number(2)},
            {"method", text("observed")}, {"attribution", m::object()}});
    };
    auto accepted = link(id("link"), origin, recording, "identified-by", std::string(key));
    auto body = m::decodeRecord(accepted.body);
    m::setMember(body, "cites", arrayOf(text(resolved)));
    accepted.body = m::encodeRecord(body);
    return {record(Recording, recording, {{"duration_ms", number(duration)}}),
        evidence(resolved, "authority-resolution/1", object({{"requested", text(key)},
            {"resolved", text(key)}, {"outcome", text("same")}})),
        evidence(observed, "catalogue-metadata/1", object({{"service", text("fixture")},
            {"item", text("track")}, {"key", text(key.substr(key.find(':') + 1))},
            {"fields", object({{"duration_ms", number(duration)}})}})), std::move(accepted)};
}

QByteArray digest(const QString &path)
{
    QFile file(path);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    require(file.open(QIODevice::ReadOnly) && hash.addData(&file), "Missing private media digest");
    return hash.result();
}

std::filesystem::path localBindingBundle(const d::HistoryPath &source, const QDir &scratch,
    const std::string &recording, const d::NativeListenOutcome &listen, const Captured &file)
{
    const auto core = take(d::CoreStore::open(source.corePath()));
    const auto history = take(d::HistoryStore::open(source));
    const auto installation = take(core.installation());
    std::set<std::string> pending{file.placement.handle.file, file.capture.evidence, file.edition,
        file.capture.recording, recording, listen.id, listen.history};
    const auto rating = take(core.groupedAnnotations(installation.listener, file.capture.recording, "rating/1"));
    for (const auto &head : rating.heads) pending.insert(head.id);
    for (const auto &found : take(core.recordingSources(file.capture.recording))) {
        if (found.id != file.placement.handle.file) continue;
        for (const auto &binding : found.bindings) {
            pending.insert(binding.links.begin(), binding.links.end());
            pending.insert(binding.playsRecording.begin(), binding.playsRecording.end());
        }
    }
    std::set<std::string> seen;
    std::map<std::pair<m::RecordKind, std::string>, m::Bytes> named;
    while (!pending.empty()) {
        const auto current = pending.extract(pending.begin()).value();
        if (!seen.insert(current).second) continue;
        require(seen.size() <= 128, "Private restore fixture exceeded its record limit");
        auto held = take(core.find(current));
        if (!held) held = take(history.find(current));
        if (!held || held->kind == "track") continue;
        const auto kind = m::recordKind(held->kind);
        auto body = m::decodeRecord(held->body);
        m::recordReferences(m::Carrier::Mlb, kind, body, [&](std::string_view ref, m::ReferenceSlot) {
            if (!seen.contains(std::string(ref))) pending.emplace(ref);
        });
        named.emplace(std::pair(kind, current), m::encodeNamed(kind, body));
    }

    const auto playlist = id("playlist");
    const auto revision = id("revision");
    auto header = object({{"format", text("mlb")}, {"profile", text("private")},
        {"version", number(1)}, {"draft", number(6)}, {"generation", text(id("generation"))},
        {"origin", text(installation.writerOrigin)},
        {"inventory", object({{"listeners", arrayOf(text(installation.listener))},
            {"histories", arrayOf(text(listen.history))}, {"playlists", arrayOf(text(playlist))},
            {"collections", {m::Value::Array{}}}})},
        {"coverage", object({{"current_state", text("partial")}, {"causal_history", text("partial")}})},
        {"omissions", arrayOf(object({{"kind", text("other")}}))}});
    const m::TransformOptions options;
    m::TransformContext context(options);
    m::TransformRecords records(&context.memory);
    for (const auto &[key, bytes] : named) records.emplace_back(key.first, bytes, &context.memory);
    using enum m::RecordKind;
    auto section = object({{"playlist", text(playlist)}, {"revision", text(revision)}, {"kind", text("playlist")}});
    records.emplace_back(Section, m::encodeNamed(Section, section), &context.memory);
    for (int n = 0; n < 2; ++n) {
        auto occurrence = object({{"id", text(id("occurrence"))}, {"recording", text(file.capture.recording)},
            {"status", text("resolved")}, {"bound_to", text(file.placement.handle.file)}, {"display", m::object()}});
        records.emplace_back(Occurrence, m::encodeNamed(Occurrence, occurrence), &context.memory);
    }

    const std::filesystem::path bundle = scratch.filePath(u"local-binding.mlb"_s).toStdString();
    m::writeCheckedDocument(m::Carrier::Mlb, header, records, bundle, context, true);
    return bundle;
}

d::GenerationId restoreBindingBundle(const char *bridge, const QString &root, const std::filesystem::path &bundle,
    const d::GenerationId *source = nullptr)
{
    QProcess process;
    QStringList args{u"restore"_s, root, QString::fromStdString(bundle.native())};
    if (source) args.push_back(QString::fromStdString(source->text()));
    process.start(QString::fromUtf8(bridge), args);
    const auto finished = process.waitForFinished(20000);
    require(finished && process.exitCode() == 0,
        "Native private bridge restore failed: " + process.readAllStandardError().toStdString());
    const auto output = QJsonDocument::fromJson(process.readAllStandardOutput()).object();
    return take(d::GenerationId::parse(output.value(u"generation"_s).toString().toStdString()));
}

void qualifyRestoration(const StoreGeneration &profile, const QDir &scratch, const QDir &album,
    const d::GenerationId &former, const d::HistoryPath &source, const Captured &original,
    const std::string &first, const d::NativeListenOutcome &listen, const char *bridge,
    const std::function<void()> &verifyReadOnly)
{
    std::cout << "Qualifying selected local and copied private bundles" << std::endl;
    const auto formerInstallation = take(take(d::CoreStore::open(source.corePath())).installation());
    {
        auto owner = open(source, d::DomainOpen::ExistingPair);
        take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{id("edit"),
            d::EditAnnotation{formerInstallation.listener, original.capture.recording, 123, d::RatingEdit{87}}, {}}));
    }
    const auto bundle = localBindingBundle(source, scratch, first, listen, original);
    const auto local = restoreBindingBundle(bridge, QString::fromStdString(profile.profile().root), bundle, &former);
    const auto localPath = take(d::HistoryPath::checked(profile.profile(), local));
    {
        const auto installed = take(take(d::CoreStore::open(localPath.corePath())).installation());
        auto owner = open(localPath, d::DomainOpen::ExistingPair);
        take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{id("edit"),
            d::SetOriginTrust{formerInstallation.writerOrigin, d::UserTrust::Grant}, {}}));
        write(*owner, "restore-rating-listener", {link(id("link"), installed.writerOrigin, installed.listener,
            "same-listener", formerInstallation.listener)});
    }
    const rt::SourceWindow window{rt::SourceOccurrence{"before-restore", original.capture.recording,
        rt::OccurrenceSource{original.placement.handle.file, {}, original.capture.track}, original.edition}};
    {
        ScanRuntime restored(profile, local);
        setting(restored, u"core.binding.restored-binding/1"_s, u"false"_s);
        restored.scan(album.path());
        expect(lookup(restored.caller, window, {}, {}).decisions, 0, rt::SourceReason::Unavailable, "");
        setting(restored, u"core.binding.restored-binding/1"_s, u"true"_s);
        restored.scan(album.path());
        const auto present = capture(localPath.corePath(), album.path(), "b.flac");
        require(present.placement.handle.file != original.placement.handle.file, "Restore reused original file instance");
        expect(lookup(restored.caller, window, {}, {}).decisions, 0, rt::SourceReason::LocalAlternative,
            present.placement.handle.file);
        require(take(take(d::HistoryStore::open(localPath)).find(listen.id)).has_value(),
            "Private restore lost the carried original listen");
        const auto rating = take(d::CoreStore::open(localPath.corePath()));
        const auto differences = take(rating.ratingDifferences(original.capture.recording));
        if (!std::ranges::any_of(differences, [&present](const auto &entry) {
            return entry.target.file == present.placement.handle.file && entry.intended == 87 && entry.difference
                && entry.version.has_value();
        })) {
            const auto listener = take(rating.installation()).listener;
            const std::array subjects{original.capture.recording, present.capture.recording};
            const auto authorities = take(rating.personalViews(listener, subjects));
            std::cerr << "Restored capture " << present.capture.recording << ", carried " << original.capture.recording << '\n';
            for (const auto &view : authorities) {
                std::cerr << "Rating view " << view.subject << " state " << static_cast<int>(view.active.state)
                    << " heads " << view.ratings.heads.size() << " foreign " << view.ratings.foreign.size() << '\n';
                for (const auto &item : take(rating.ratingDifferences(view.subject))) {
                    std::cerr << "Difference " << item.target.file << " expected " << present.placement.handle.file
                        << " state " << static_cast<int>(item.target.state) << " score " << item.intended.value_or(-1) << '\n';
                }
            }
            throw std::runtime_error("A restored rating did not propose a freshly captured local copy");
        }
        require(take(rating.ratingIntents("")).empty(), "The restored rating armed executable work");
        restored.stop();
    }
    const auto foreignRoot = scratch.filePath(u"foreign"_s);
    require(QDir().mkpath(foreignRoot), "Missing private foreign profile");
    QFile foreignDirectory(foreignRoot);
    require(foreignDirectory.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner),
        "Foreign profile is not private");
    const auto foreign = restoreBindingBundle(bridge, foreignRoot, bundle);
    require(qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(foreignRoot)), "Cannot select the separate private profile");
    const auto foreignProfile = StoreGeneration::select();
    ScanRuntime foreignRuntime(foreignProfile, foreign);
    foreignRuntime.scan(album.path(), false, false, true);
    expect(lookup(foreignRuntime.caller, window, {}, {}).decisions, 0, rt::SourceReason::Unavailable, "");
    foreignRuntime.stop();
    verifyReadOnly();

    require(qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(QString::fromStdString(profile.profile().root))),
        "Cannot reselect the local restored profile");
    const auto target = album.filePath(u"b.flac"_s);
    const auto other = album.filePath(u"a.flac"_s);
    const auto outside = album.filePath(u"c.flac"_s);
    const auto untouched = std::pair{digest(other), digest(outside)};
    ScanRuntime restored(profile, local);
    // Persisting a queued restored file whose Track carries only localFile
    // must record the inherited recording rather than the provisional scanner
    // recording so rating selection and Apply remain authorized.
    const auto restoredPresent = capture(localPath.corePath(), album.path(), "b.flac");
    {
        const auto witness = scanPathWitness(QFile::encodeName(target).toStdString());
        require(witness.has_value(), "Restored fixture witness missing");
        Track bare;
        bare.path = target.toStdString();
        bare.localFile = LocalFileIdentity{
            restoredPresent.placement.handle.file, restoredPresent.placement.handle.version, *witness};
        std::optional<bool> flushed;
        restored.caller.post([bare, &restored, &flushed](AppCore &app) {
            app.player()->resetQueue({bare}, 0);
            app.queueSession()->flushCoreQueue([&restored, &flushed](bool ok) {
                muzaiten::native::postGuarded(*restored.loop, restored.caller.aliveToken(), [&flushed, ok] { flushed = ok; });
            });
        });
        require(QTest::qWaitFor([&] { return flushed.has_value(); }, 8000) && *flushed,
            "Restored queue flush failed");
        const auto provisionalOccurrences = coreSql(profile, local,
            "SELECT count(*) FROM occurrence o JOIN identity r ON r.rid=o.recording_rid WHERE r.public_id=?1",
            {restoredPresent.capture.recording});
        require(provisionalOccurrences.size() == 1 && provisionalOccurrences[0][0] == "0",
            "Persisting a restored queue entry referenced its provisional scanner recording");
        const auto inheritedOccurrences = coreSql(profile, local,
            "SELECT count(*) FROM occurrence o JOIN ops_queue_doc q ON q.playlist_rid=o.playlist_rid "
            "JOIN identity r ON r.rid=o.recording_rid WHERE q.role='current' AND o.current=1 AND r.public_id=?1",
            {original.capture.recording});
        require(inheritedOccurrences.size() == 1 && inheritedOccurrences[0][0] == "1",
            "Persisting a restored queue entry did not record its inherited recording");
    }
    useRatingReview(restored, target, u"Apply"_s, target, u"restored"_s);
    require(QTest::qWaitFor([&] {
        const auto rating = take(d::CoreStore::open(localPath.corePath()));
        const auto page = take(rating.ratingReview({}));
        return std::ranges::any_of(page, [&](const auto &entry) {
            return entry.path == target.toStdString() && entry.target.state == d::RatingIntentState::Published;
        });
    }, 15000), "Fresh native Apply did not publish the restored copy: " + restored.notice.toStdString());
    restored.stop();
    {
        const auto provisionalAfterStop = coreSql(profile, local,
            "SELECT count(*) FROM occurrence o JOIN identity r ON r.rid=o.recording_rid WHERE r.public_id=?1",
            {restoredPresent.capture.recording});
        require(provisionalAfterStop.size() == 1 && provisionalAfterStop[0][0] == "0",
            "Rating review queue persistence referenced the provisional scanner recording");
    }
    {
        TagLib::FileRef file(QFile::encodeName(target).constData());
        require(!file.isNull() && file.properties().value("RATING").toString() == TagLib::String("87")
            && std::pair{digest(other), digest(outside)} == untouched,
            "Fresh native Apply changed another restored file or published a different rating");
    }

    // Verify rating publication retained content proofs, advanced ops_binding_source,
    // kept the restored file in SourceIndex, unwedged MBID grouping, and preserved
    // rating selection on MBID-grouped positioned restored files.
    const auto verifyContentAndSource = [&](const QString &mediaPath, const QString &rootPath, const char *relativeName) {
        const auto current = capture(localPath.corePath(), rootPath, relativeName);
        const auto expectedHex = digest(mediaPath).toHex().toStdString();
        struct stat rootStat {};
        require(lstat(QFile::encodeName(rootPath).constData(), &rootStat) == 0, "Missing media root stat");
        const auto contentRows = coreSql(profile, local,
            "SELECT w.whole, w.root_device, w.root_inode FROM identity i "
            "JOIN ops_file_capture c ON c.file_rid=i.rid "
            "JOIN ops_binding_content w ON w.file_rid=i.rid AND w.version=c.version "
            "WHERE i.public_id=?1", {current.placement.handle.file});
        require(contentRows.size() == 1 && contentRows[0][0] == expectedHex
            && contentRows[0][1] == std::to_string(rootStat.st_dev)
            && contentRows[0][2] == std::to_string(rootStat.st_ino),
            "Rating publication did not retain verified ops_binding_content proofs");
        const auto sourceRows = coreSql(profile, local,
            "SELECT s.capture_evidence, s.digest FROM identity i "
            "JOIN ops_binding_source s ON s.file_rid=i.rid WHERE i.public_id=?1",
            {current.placement.handle.file});
        require(!sourceRows.empty() && std::ranges::all_of(sourceRows, [&](const auto &row) {
            return row[0] == current.capture.evidence && row[1] == expectedHex;
        }), "Rating publication left ops_binding_source stale");
        return current;
    };

    const auto ratedFirst = verifyContentAndSource(target, album.path(), "b.flac");
    {
        ScanRuntime afterRate(profile, local);
        expect(lookup(afterRate.caller, window, {}, {}).decisions, 0, rt::SourceReason::LocalAlternative,
            ratedFirst.placement.handle.file);
        afterRate.stop();
    }

    // Group the restored recording and the fresh scanner recording via the Recording MBID bucket.
    const auto mbidKey = recordingKey(beforeCode);
    const auto mbidDerived = m::TypeId::forAuthorityRecord(mbidKey).format();
    const auto mbidOrigin = id("origin");
    {
        auto owner = open(localPath, d::DomainOpen::ExistingPair);
        write(*owner, "restore-mbid-authority", authority(mbidKey, mbidDerived, mbidOrigin, 150));
        take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{"restore-mbid-trust",
            d::SetOriginTrust{mbidOrigin, d::UserTrust::Grant}, {}}));
    }
    {
        ScanRuntime grouped(profile, local);
        grouped.scan(album.path());
        const auto bucketRows = coreSql(profile, local,
            "SELECT pending, reason FROM ops_binding_work WHERE scope='recording' AND subject=?1", {mbidKey});
        require(bucketRows.size() == 1 && bucketRows[0][0] == std::string("0")
            && bucketRows[0][1] == std::string("qualified"),
            "MBID bucket remained wedged after rating a restored file");
        const auto coreReader = take(d::CoreStore::open(localPath.corePath()));
        const auto group = take(coreReader.canonical(d::AliasRelation::SameAs, original.capture.recording));
        require(std::ranges::binary_search(group.members, ratedFirst.capture.recording),
            "MBID bucket did not group restored and live scanner recordings");
        const auto selection = take(coreReader.ratingSelection(target.toStdString()));
        require(selection.has_value() && selection->file == ratedFirst.placement.handle.file,
            "MBID-grouped positioned restored file failed ratingSelection with BindingConflict");
        const auto [groupedEdit, groupedState] = rateThroughRuntime(grouped, localPath.corePath(), target, 95);
        require(groupedState == d::RatingIntentState::NeedsApply,
            "Expected NeedsApply after MBID grouping expanded the restored file's bindings, got "
            + std::to_string(static_cast<int>(groupedState)));
        useRatingReview(grouped, target, u"Apply"_s);
        const bool appliedGrouped = QTest::qWaitFor([&] {
            const auto reader = take(d::CoreStore::open(localPath.corePath()));
            const auto rows = take(reader.ratingIntents(groupedEdit));
            return std::ranges::any_of(rows, [&](const auto &row) {
                return row.target.file == ratedFirst.placement.handle.file
                    && row.target.state == d::RatingIntentState::Published;
            });
        }, 15000);
        if (!appliedGrouped) {
            const auto reader = take(d::CoreStore::open(localPath.corePath()));
            const auto rows = take(reader.ratingIntents(groupedEdit));
            std::string detail = "Apply did not publish MBID-grouped positioned restored file; rows:";
            for (const auto &row : rows) {
                detail += " [" + row.target.file + " id=" + std::to_string(row.target.id)
                    + " state=" + std::to_string(static_cast<int>(row.target.state)) + "]";
            }
            detail += " notices: " + grouped.notices.join(u" | "_s).toStdString();
            throw std::runtime_error(detail);
        }
        waitRatingIdle(grouped);
        const auto [directEdit, directState] = rateThroughRuntime(grouped, localPath.corePath(), target, 98);
        require(directState == d::RatingIntentState::Published,
            "Direct re-rating on MBID-grouped positioned restored file did not publish: "
            + std::to_string(static_cast<int>(directState)));
        (void)directEdit;
        expect(lookup(grouped.caller, window, {}, {}).decisions, 0, rt::SourceReason::LocalAlternative,
            ratedFirst.placement.handle.file);
        grouped.stop();
    }
    {
        TagLib::FileRef reRated(QFile::encodeName(target).constData());
        require(!reRated.isNull() && reRated.properties().value("RATING").toString() == TagLib::String("98"),
            "MBID-grouped positioned restored file did not publish direct re-rating");
    }
    const auto ratedSecond = verifyContentAndSource(target, album.path(), "b.flac");

    // Verify prepareLocalBindingRestore still works on the rated file.
    {
        const auto sourceCore = take(d::CoreStore::open(localPath.corePath()));
        const auto sourceInstall = take(sourceCore.installation());
        std::vector<std::string> ids{ratedSecond.placement.handle.file, ratedSecond.capture.evidence};
        for (const auto &targetId : {ratedSecond.capture.recording, *ratedSecond.capture.track}) {
            const auto heads = take(sourceCore.linkHeads({ratedSecond.placement.handle.file, "file-of",
                d::EntityTarget{targetId}}));
            ids.insert(ids.end(), heads.heads.ids.begin(), heads.heads.ids.end());
        }
        const auto playHeads = take(sourceCore.linkHeads({*ratedSecond.capture.track, "plays-recording",
            d::EntityTarget{ratedSecond.capture.recording}}));
        ids.insert(ids.end(), playHeads.heads.ids.begin(), playHeads.heads.ids.end());
        std::ranges::sort(ids);
        const auto dup = std::ranges::unique(ids);
        ids.erase(dup.begin(), dup.end());
        std::vector<std::pair<m::RecordKind, m::Bytes>> ownedRecords;
        for (const auto &recordId : ids) {
            const auto held = take(sourceCore.find(recordId));
            require(held.has_value(), "Missing held record for rated prepareLocalBindingRestore check");
            ownedRecords.emplace_back(m::recordKind(held->kind), held->body);
        }
        std::vector<d::CatalogueRecord> batchRecords;
        for (const auto &[kind, body] : ownedRecords) batchRecords.push_back({kind, body});
        const auto nextGen = d::GenerationId::mint();
        const auto nextPath = take(d::CorePath::checked(profile.profile(), nextGen));
        const auto restoreProof = take(d::CoreStore::prepareLocalBindingRestore(nextPath, local,
            std::string(64, 'a'), {{m::Carrier::Mlb, sourceInstall.writerOrigin, {}, {}}, batchRecords}));
        const auto expectedHex = digest(target).toHex().toStdString();
        require(!restoreProof->sources().empty()
            && std::ranges::any_of(restoreProof->sources(), [&](const auto &src) {
                return src.file == ratedSecond.placement.handle.file && src.evidence == ratedSecond.capture.evidence
                    && src.digest == expectedHex;
            }), "prepareLocalBindingRestore dropped the rated file or carried a stale digest");
    }

    // Negative controls: independent competing edition and independent non-scanner support on the scanner track both conflict.
    {
        const auto install = take(take(d::CoreStore::open(localPath.corePath())).installation());
        const auto competingRelease = id("release"), competingTrack = id("track"), competingLink = id("link");
        auto trackObj = object({{"id", text(competingTrack)}, {"position", number(1)}});
        auto medium = object({{"position", number(1)}, {"tracks", arrayOf(std::move(trackObj))}});
        {
            auto owner = open(localPath, d::DomainOpen::ExistingPair);
            write(*owner, "independent-competing-edition", {
                record(m::RecordKind::Release, competingRelease, {{"title", text("Competing Restored Edition")},
                    {"media", arrayOf(std::move(medium))}}),
                link(id("link"), install.writerOrigin, competingTrack, "plays-recording", ratedSecond.capture.recording),
                link(competingLink, install.writerOrigin, ratedSecond.placement.handle.file, "file-of", competingTrack)});
        }
        require(!take(take(d::CoreStore::open(localPath.corePath())).ratingSelection(target.toStdString())).has_value(),
            "Genuine competing edition on restored file was not rejected");
        {
            auto owner = open(localPath, d::DomainOpen::ExistingPair);
            write(*owner, "retract-competing-edition", {link(id("link"), install.writerOrigin,
                ratedSecond.placement.handle.file, "file-of", competingTrack, "retracted", competingLink)});
        }
        require(take(take(d::CoreStore::open(localPath.corePath())).ratingSelection(target.toStdString())).has_value(),
            "Retracting independent competing edition did not restore rating selection");

        const auto extraScannerSlotLink = id("link");
        {
            auto owner = open(localPath, d::DomainOpen::ExistingPair);
            write(*owner, "independent-second-edition", {link(extraScannerSlotLink, install.writerOrigin,
                ratedSecond.placement.handle.file, "file-of", *ratedSecond.capture.track)});
        }
        require(!take(take(d::CoreStore::open(localPath.corePath())).ratingSelection(target.toStdString())).has_value(),
            "Independent non-scanner support on scanner edition beside restored edition was not rejected");
    }
    std::cout << "Fresh native Apply published only the selected restored copy and preserved proofs, SourceIndex, MBID grouping and restore" << std::endl;
}

void qualifyMovedAndRatedBindings(const QDir &scratch)
{
    const auto prevRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = qScopeGuard([&] { qputenv("MUZAITEN_STATE_ROOT", prevRoot); });
    const auto area = scratch.filePath(u"moved-rated"_s);
    const auto mediaRoot = area + u"/music"_s;
    const auto subDirPath = mediaRoot + u"/sub"_s;
    require(QDir().mkpath(area + u"/profile"_s) && QDir().mkpath(subDirPath), "Missing moved-rated fixture dirs");
    require(qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(area + u"/profile"_s)), "Cannot isolate moved-rated profile");

    const auto profile = StoreGeneration::select();
    const auto generation = d::GenerationId::mint();
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    const auto &corePath = path.corePath();
    auto owner = open(path, d::DomainOpen::InitializePair);
    owner.reset();

    const QDir subDir(subDirPath);
    const auto ungrouped = media(subDir, u"ungrouped.flac"_s);
    const auto grouped = media(subDir, u"grouped.flac"_s);
    const auto plain = media(subDir, u"plain.flac"_s);
    retag(ungrouped, "Ungrouped Move Track", "1", {});
    retag(grouped, "Grouped Move Track", "2", afterCode);
    retag(plain, "Plain Conflict Track", "3", {});

    Captured initialUngrouped, initialGrouped, initialPlain;
    {
        ScanRuntime runtime(profile, generation);
        setting(runtime, u"core.binding.local-move/1"_s, u"true"_s);
        setting(runtime, u"core.binding.recording-mbid-bucket/1"_s, u"true"_s);
        runtime.scan(mediaRoot, false, false, true);
        initialUngrouped = capture(corePath, mediaRoot, "sub/ungrouped.flac");
        initialGrouped = capture(corePath, mediaRoot, "sub/grouped.flac");
        initialPlain = capture(corePath, mediaRoot, "sub/plain.flac");

        // Rate the subdirectory file first, verifying root_device/root_inode match mediaRoot (not sub/).
        const auto [initialEdit, initialState] = rateThroughRuntime(runtime, corePath, ungrouped, 80);
        require(initialState == d::RatingIntentState::Published,
            "Subdirectory file rating did not publish: " + std::to_string(static_cast<int>(initialState)));
        (void)initialEdit;
        struct stat rootStat {};
        require(lstat(QFile::encodeName(mediaRoot).constData(), &rootStat) == 0, "Missing media root stat");
        const auto ratedHex = digest(ungrouped).toHex().toStdString();
        const auto rows = coreSql(profile, generation,
            "SELECT w.whole, w.root_device, w.root_inode FROM identity i "
            "JOIN ops_file_capture c ON c.file_rid=i.rid "
            "JOIN ops_binding_content w ON w.file_rid=i.rid AND w.version=c.version "
            "WHERE i.public_id=?1", {initialUngrouped.placement.handle.file});
        require(rows.size() == 1 && rows[0][0] == ratedHex
            && rows[0][1] == std::to_string(rootStat.st_dev)
            && rows[0][2] == std::to_string(rootStat.st_ino),
            "Rated subdirectory file did not record scan root device/inode and new whole digest");
        runtime.stop();
    }

    // Move both files within the scan root after rating.
    const auto movedUngrouped = subDir.filePath(u"ungrouped-moved.flac"_s);
    const auto movedGrouped = subDir.filePath(u"grouped-moved.flac"_s);
    require(QFile::rename(ungrouped, movedUngrouped) && QFile::rename(grouped, movedGrouped),
        "Could not move rated/positioned fixtures");

    const auto groupedKey = recordingKey(afterCode);
    const auto groupedDerived = m::TypeId::forAuthorityRecord(groupedKey).format();
    const auto groupedOrigin = id("origin");
    {
        auto writer = open(path, d::DomainOpen::ExistingPair);
        write(*writer, "moved-mbid-authority", authority(groupedKey, groupedDerived, groupedOrigin, 150));
        take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{"moved-mbid-trust",
            d::SetOriginTrust{groupedOrigin, d::UserTrust::Grant}, {}}));
    }

    const rt::SourceWindow ungroupedWindow{rt::SourceOccurrence{"moved-ungrouped", initialUngrouped.capture.recording,
        rt::OccurrenceSource{initialUngrouped.placement.handle.file, {}, initialUngrouped.capture.track},
        initialUngrouped.edition}};
    const rt::SourceWindow groupedWindow{rt::SourceOccurrence{"moved-grouped", initialGrouped.capture.recording,
        rt::OccurrenceSource{initialGrouped.placement.handle.file, {}, initialGrouped.capture.track},
        initialGrouped.edition}};

    {
        ScanRuntime runtime(profile, generation);
        runtime.scan(mediaRoot);
        const auto afterMoveUngrouped = capture(corePath, mediaRoot, "sub/ungrouped-moved.flac");
        const auto afterMoveGrouped = capture(corePath, mediaRoot, "sub/grouped-moved.flac");
        require(afterMoveUngrouped.placement.handle.file != initialUngrouped.placement.handle.file
            && afterMoveUngrouped.capture.recording != initialUngrouped.capture.recording,
            "Moved rated file did not receive fresh file/recording identities");
        expect(lookup(runtime.caller, ungroupedWindow, {}, {}).decisions, 0, rt::SourceReason::LocalAlternative,
            afterMoveUngrouped.placement.handle.file);
        expect(lookup(runtime.caller, groupedWindow, {}, {}).decisions, 0, rt::SourceReason::LocalAlternative,
            afterMoveGrouped.placement.handle.file);

        // Ungrouped local-move/1 file must select its inherited recording and publish cleanly.
        {
            const auto reader = take(d::CoreStore::open(corePath));
            const auto sel = take(reader.ratingSelection(movedUngrouped.toStdString()));
            require(sel.has_value() && sel->recording == initialUngrouped.capture.recording
                && sel->file == afterMoveUngrouped.placement.handle.file,
                "Ungrouped local-move/1 file failed ratingSelection");
            const auto groupedSel = take(reader.ratingSelection(movedGrouped.toStdString()));
            require(groupedSel.has_value() && groupedSel->file == afterMoveGrouped.placement.handle.file,
                "MBID-grouped positioned local-move/1 file failed ratingSelection");
        }

        const auto [movedUngroupedEdit, movedUngroupedState] = rateThroughRuntime(runtime, corePath, movedUngrouped, 91);
        require(movedUngroupedState == d::RatingIntentState::Published,
            "Ungrouped moved file rating did not publish: " + std::to_string(static_cast<int>(movedUngroupedState)));
        const auto [movedGroupedEdit, movedGroupedState] = rateThroughRuntime(runtime, corePath, movedGrouped, 77);
        require(movedGroupedState == d::RatingIntentState::Published,
            "MBID-grouped moved file rating did not publish: " + std::to_string(static_cast<int>(movedGroupedState)));
        (void)movedUngroupedEdit;
        (void)movedGroupedEdit;
        expect(lookup(runtime.caller, ungroupedWindow, {}, {}).decisions, 0, rt::SourceReason::LocalAlternative,
            afterMoveUngrouped.placement.handle.file);
        expect(lookup(runtime.caller, groupedWindow, {}, {}).decisions, 0, rt::SourceReason::LocalAlternative,
            afterMoveGrouped.placement.handle.file);

        for (const auto &[p, name, expectedRating] : {
                 std::tuple{movedUngrouped, "sub/ungrouped-moved.flac", "91"},
                 std::tuple{movedGrouped, "sub/grouped-moved.flac", "77"}}) {
            TagLib::FileRef checkTags(QFile::encodeName(p).constData());
            require(!checkTags.isNull()
                && checkTags.properties().value("RATING").toString() == TagLib::String(expectedRating),
                "Moved file rating was not written to disk");
            const auto updated = capture(corePath, mediaRoot, name);
            const auto hex = digest(p).toHex().toStdString();
            const auto srcRows = coreSql(profile, generation,
                "SELECT s.capture_evidence, s.digest, w.whole FROM identity i "
                "JOIN ops_binding_source s ON s.file_rid=i.rid "
                "JOIN ops_file_capture c ON c.file_rid=i.rid "
                "JOIN ops_binding_content w ON w.file_rid=i.rid AND w.version=c.version "
                "WHERE i.public_id=?1", {updated.placement.handle.file});
            require(!srcRows.empty() && std::ranges::all_of(srcRows, [&](const auto &r) {
                return r[0] == updated.capture.evidence && r[1] == hex && r[2] == hex;
            }), "Rated local-move/1 file lost binding proof or source linkage");
        }
        runtime.stop();
    }

    // Double move (move A->B -> rate -> move B->C -> rate again) must preserve the single original
    // inherited lineage across chained moves for both ungrouped and MBID-grouped files.
    const auto movedUngrouped2 = subDir.filePath(u"ungrouped-moved-2.flac"_s);
    const auto movedGrouped2 = subDir.filePath(u"grouped-moved-2.flac"_s);
    require(QFile::rename(movedUngrouped, movedUngrouped2) && QFile::rename(movedGrouped, movedGrouped2),
        "Could not perform second move on rated fixtures");
    {
        ScanRuntime runtime(profile, generation);
        runtime.scan(mediaRoot);
        const auto secondMoveUngrouped = capture(corePath, mediaRoot, "sub/ungrouped-moved-2.flac");
        const auto secondMoveGrouped = capture(corePath, mediaRoot, "sub/grouped-moved-2.flac");
        const auto ungroupedSources = coreSql(profile, generation,
            "SELECT s.target FROM identity i JOIN ops_binding_source s ON s.file_rid=i.rid "
            "WHERE i.public_id=?1 ORDER BY s.target", {secondMoveUngrouped.placement.handle.file});
        require(!ungroupedSources.empty()
            && std::ranges::any_of(ungroupedSources, [&](const auto &r) { return r[0] == initialUngrouped.capture.recording; })
            && std::ranges::none_of(ungroupedSources, [&](const auto &r) {
                return r[0] != initialUngrouped.capture.recording && r[0] != initialUngrouped.capture.track;
            }), "Second move propagated intermediate provisional scanner recordings into ops_binding_source");
        expect(lookup(runtime.caller, ungroupedWindow, {}, {}).decisions, 0, rt::SourceReason::LocalAlternative,
            secondMoveUngrouped.placement.handle.file);
        expect(lookup(runtime.caller, groupedWindow, {}, {}).decisions, 0, rt::SourceReason::LocalAlternative,
            secondMoveGrouped.placement.handle.file);
        {
            const auto reader = take(d::CoreStore::open(corePath));
            const auto sel2 = take(reader.ratingSelection(movedUngrouped2.toStdString()));
            require(sel2.has_value() && sel2->recording == initialUngrouped.capture.recording
                && sel2->file == secondMoveUngrouped.placement.handle.file,
                "Second verified move made ungrouped rated file unselectable");
            const auto groupedSel2 = take(reader.ratingSelection(movedGrouped2.toStdString()));
            require(groupedSel2.has_value() && groupedSel2->file == secondMoveGrouped.placement.handle.file,
                "Second verified move made MBID-grouped rated file unselectable");
        }
        const auto [edit2, state2] = rateThroughRuntime(runtime, corePath, movedUngrouped2, 64);
        require(state2 == d::RatingIntentState::Published,
            "Rating after second move on ungrouped file did not publish: " + std::to_string(static_cast<int>(state2)));
        const auto [gEdit2, gState2] = rateThroughRuntime(runtime, corePath, movedGrouped2, 55);
        require(gState2 == d::RatingIntentState::Published,
            "Rating after second move on MBID-grouped file did not publish: " + std::to_string(static_cast<int>(gState2)));
        (void)edit2;
        (void)gEdit2;
        TagLib::FileRef check2(QFile::encodeName(movedUngrouped2).constData());
        require(!check2.isNull() && check2.properties().value("RATING").toString() == TagLib::String("64"),
            "Second-move rating was not written to disk");
        expect(lookup(runtime.caller, ungroupedWindow, {}, {}).decisions, 0, rt::SourceReason::LocalAlternative,
            secondMoveUngrouped.placement.handle.file);
        runtime.stop();
    }

    // Negative controls: independent support on an intermediate moved placement prevents both silent bypass and retirement.
    for (const auto *kind : {"file-of", "plays-recording", "plays-recording-same", "listing-of",
             "listing-of-track", "same-as", "same-as-track", "annotation", "occurrence", "rating-act", "ext-about"}) {
        const QString tag = QString::fromLatin1(kind);
        const auto compA = media(subDir, u"comp-"_s + tag + u"-a.flac"_s);
        retag(compA, ("Competing " + std::string(kind)).c_str(), "1", {});
        {
            ScanRuntime runtime(profile, generation);
            runtime.scan(mediaRoot);
            runtime.stop();
        }
        if (std::string_view(kind) == "rating-act") {
            ScanRuntime runtime(profile, generation);
            setting(runtime, u"core.binding.local-move/1"_s, u"false"_s);
            runtime.stop();
        }
        const auto compB = subDir.filePath(u"comp-"_s + tag + u"-b.flac"_s);
        require(QFile::rename(compA, compB), "Could not move competing-chain fixture A->B");
        {
            ScanRuntime runtime(profile, generation);
            runtime.scan(mediaRoot);
            runtime.stop();
        }
        const auto relB = ("sub/comp-" + std::string(kind) + "-b.flac");
        const auto mid = capture(corePath, mediaRoot, relB);
        const auto &rec = mid.capture.recording;
        const auto &trk = mid.capture.track.value();
        if (std::string_view(kind) == "rating-act") {
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto cmd = ratingCommand(corePath, compB, id("edit"), 50);
                const auto edit = take(submit<d::CoreCommandOutcome>(*writer, cmd));
                require(std::get<d::EditLocalRating>(cmd.body).selected.recording == rec,
                    "rating-act fixture did not target intermediate recording");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{id("edit"),
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Cancel, edit.ratingTargets[0].id, {}}, {}}));
            }
            ScanRuntime runtime(profile, generation);
            setting(runtime, u"core.binding.local-move/1"_s, u"true"_s);
            runtime.scan(mediaRoot, true);
            runtime.stop();
            require(!coreSql(profile, generation, "SELECT edit FROM ops_rating_act WHERE recording=?1", {rec}).empty(),
                "rating-act fixture lost ops_rating_act");
        } else {
            auto writer = open(path, d::DomainOpen::ExistingPair);
            const auto install = take(take(d::CoreStore::open(corePath)).installation());
            const auto &originId = install.writerOrigin;
            if (std::string_view(kind) == "file-of") {
                write(*writer, id("edit"), {link(id("link"), originId, mid.placement.handle.file, "file-of", rec)});
            } else if (std::string_view(kind) == "plays-recording") {
                const auto otherTrack = id("track");
                write(*writer, id("edit"), {release(id("release"), otherTrack),
                    link(id("link"), originId, otherTrack, "plays-recording", rec)});
            } else if (std::string_view(kind) == "plays-recording-same") {
                write(*writer, id("edit"), {link(id("link"), originId, trk, "plays-recording", rec)});
            } else if (std::string_view(kind) == "listing-of" || std::string_view(kind) == "listing-of-track") {
                const auto l = id("listing");
                write(*writer, id("edit"), {listing(l, "alpha"),
                    link(id("link"), originId, l, "listing-of", std::string_view(kind) == "listing-of-track" ? trk : rec)});
            } else if (std::string_view(kind) == "same-as") {
                const auto otherRec = id("recording");
                write(*writer, id("edit"), {record(m::RecordKind::Recording, otherRec),
                    link(id("link"), originId, rec, "same-as", otherRec)});
            } else if (std::string_view(kind) == "same-as-track") {
                const auto otherTrack = id("track");
                write(*writer, id("edit"), {release(id("release"), otherTrack),
                    link(id("link"), originId, trk, "same-as", otherTrack)});
            } else if (std::string_view(kind) == "annotation") {
                write(*writer, id("edit"), {record(m::RecordKind::Annotation, id("annotation"),
                    {{"origin", text(originId)}, {"listener", text(install.listener)}, {"subject", text(rec)},
                        {"kind", text("rating/1")}, {"state", text("set")}, {"value", number(50)},
                        {"at", number(25)}, {"edit", text(id("edit"))}, {"supersedes", m::Value{m::Value::Array{}}}})});
            } else if (std::string_view(kind) == "occurrence") {
                auto occ = object({{"display", object({{"title", text("Held track")}})},
                    {"recording", text(rec)}, {"status", text("resolved")}});
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{id("edit"),
                    d::PlaylistCommand{d::CreatePlaylist{"Probe", "", "manual", "private", false, false,
                        {{m::encodeRecord(occ)}}}}, install.frontier}));
            } else if (std::string_view(kind) == "ext-about") {
                write(*writer, id("edit"), {record(m::RecordKind::Ext, id("ext"),
                    {{"kind", text("org.muzaiten.test-ext/1")}, {"class", text("private")},
                        {"about", arrayOf(text(rec))}, {"value", m::object()}})});
            }
        }
        require(!take(take(d::CoreStore::open(corePath)).ratingSelection(compB.toStdString())).has_value(),
            std::string("Independent intermediate support (") + kind + ") stayed selectable before next move");
        const auto compC = subDir.filePath(u"comp-"_s + tag + u"-c.flac"_s);
        require(QFile::rename(compB, compC), "Could not move competing-chain fixture B->C");
        {
            ScanRuntime runtime(profile, generation);
            runtime.scan(mediaRoot);
            const auto relC = ("sub/comp-" + std::string(kind) + "-c.flac");
            const auto end = capture(corePath, mediaRoot, relC);
            const auto carriedRows = coreSql(profile, generation,
                "SELECT s.target FROM ops_binding_source s JOIN identity i ON s.file_rid=i.rid WHERE i.public_id=?1",
                {end.placement.handle.file});
            const auto carries = [&](const std::string &targetId) {
                return std::ranges::any_of(carriedRows, [&](const auto &r) { return r[0] == targetId; });
            };
            const bool trackOnly = std::string_view(kind) == "listing-of-track"
                || std::string_view(kind) == "same-as-track";
            require(!take(take(d::CoreStore::open(corePath)).ratingSelection(compC.toStdString())).has_value()
                && carries(trk) && (trackOnly || carries(rec)),
                std::string("Independent intermediate support (") + kind + ") was retired across move");
            runtime.stop();
        }
    }

    // Scanner admits the exact published output (both proof-bearing and proof-less) before recovery settles,
    // plus negative control preserving independent replacements.
    {
        namespace scanner = muzaiten::scanner;
        const auto stageRoot = area + u"/race-stages"_s;
        require(QDir().mkpath(stageRoot) && chmod(QFile::encodeName(stageRoot).constData(), 0700) == 0,
            "Missing scanner-race stage root");
        const auto runScannerCapture = [&](d::DomainCoordinator &writer, const QString &filePath,
            const std::string &relPath, bool withProof) {
            const auto reader = take(d::CoreStore::open(corePath));
            const auto rootToken = take(reader.fileRoot(mediaRoot.toStdString()));
            require(rootToken.has_value(), "Missing scanner root for scanner-before-settlement fixture");
            const auto beforePlacement = take(reader.filePlacement(rootToken->root, relPath));
            require(beforePlacement.has_value(), "Missing placement for scanner-before-settlement fixture");
            const auto liveWitness = scanPathWitness(filePath.toStdString());
            require(liveWitness.has_value(), "Missing live witness for scanner-before-settlement fixture");
            const auto scan = take(submit<d::CoreCommandOutcome>(writer,
                d::CoreCommand{id("edit"), d::BeginFileScan{mediaRoot.toStdString()}, {}}));
            require(scan.fileScan.has_value(), "Could not start scanner-race scan");
            const auto placed = take(submit<d::CoreCommandOutcome>(writer,
                d::CoreCommand{id("edit"), d::UpdateFilePlacements{*scan.fileScan,
                    {{relPath, beforePlacement->handle.version, liveWitness->signature, true}}}, {}}));
            require(placed.filePlacements.size() == 1, "Could not advance placement in scanner race");
            Track track;
            MetadataBlob::FullMetadata meta;
            const auto readWitness = TagReader().readObserved(filePath.toStdString(), liveWitness->signature, track, meta);
            require(readWitness && readWitness == liveWitness, "Could not read tags in scanner race");
            const auto encoded = MetadataBlob::encode(meta);
            track.fullMetadataBlob = encoded.data;
            track.fullMetadataRawSize = encoded.rawSize;
            std::shared_ptr<const d::binding::FileContentProof> proof;
            if (withProof) {
                proof = d::binding::FileContentProof::readVerified(mediaRoot.toStdString(), relPath,
                    *liveWitness, track, digest(filePath).toHex().toStdString());
                require(proof != nullptr, "Could not build proof-bearing scanner capture");
            }
            take(submit<d::CoreCommandOutcome>(writer, d::CoreCommand{id("edit"),
                d::CompleteFileCapture{{*scan.fileScan, relPath, placed.filePlacements.front(), liveWitness->signature},
                    *liveWitness, muzaiten::scanner::fileTagCaptureFromTrack(track), std::move(proof)}, {}}));
            take(submit<d::CoreCommandOutcome>(writer, d::CoreCommand{id("edit"),
                d::FinishFileScan{*scan.fileScan, true, ScanRootAvailability::Available, {}}, {}}));
        };

        for (const bool withProof : {true, false}) {
            const QString prefix = withProof ? u"race-proof"_s : u"race-proofless"_s;
            const auto srcPath = media(subDir, prefix + u"-a.flac"_s);
            retag(srcPath, withProof ? "Race Proof Track" : "Race Proofless Track", "1", {});
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto orig = capture(corePath, mediaRoot, ("sub/" + prefix + "-a.flac").toStdString());
            const auto dstRel = ("sub/" + prefix + "-b.flac").toStdString();
            const auto dstPath = subDir.filePath(prefix + u"-b.flac"_s);
            require(QFile::rename(srcPath, dstPath), "Could not move scanner-race fixture");
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto movedCap = capture(corePath, mediaRoot, dstRel);
            const rt::SourceWindow raceWindow{rt::SourceOccurrence{prefix.toStdString(), orig.capture.recording,
                rt::OccurrenceSource{orig.placement.handle.file, {}, orig.capture.track}, orig.edition}};

            std::int64_t intentId = 0;
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto editId = id("edit");
                const auto outcome = take(submit<d::CoreCommandOutcome>(*writer, ratingCommand(corePath, dstPath, editId, 88)));
                require(outcome.ratingTargets.size() == 1 && outcome.ratingTargets.front().state == d::RatingIntentState::Pending,
                    "Scanner-race intent was not pending");
                intentId = outcome.ratingTargets.front().id;
                const auto attemptId = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptId,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot.toStdString());
                require(stage.has_value(), "Could not prepare scanner-race rating mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare scanner-race publication");
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish scanner-race file");
                runScannerCapture(*writer, dstPath, dstRel, withProof);
                const auto staleEntry = writer->sourceIndex()->find(orig.capture.recording);
                require(!staleEntry || std::ranges::none_of(staleEntry->sources, [&](const auto &src) {
                    return src.accepted.id == movedCap.placement.handle.file;
                }), "Expected scanner capture before settlement to temporarily drop moved file from SourceIndex");
            }
            const auto publishedHex = digest(dstPath).toHex().toStdString();
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(QTest::qWaitFor([&] {
                    const auto rows = coreSql(profile, generation,
                        "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                        "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                        {std::to_string(intentId)});
                    return rows.size() == 1 && rows[0][0] == std::string("12") && rows[0][1] == std::string("1");
                }, 10000), "Scanner-before-settlement recovery did not settle Published");
                waitRatingIdle(runtime);
                expect(lookup(runtime.caller, raceWindow, {}, {}).decisions, 0, rt::SourceReason::LocalAlternative,
                    movedCap.placement.handle.file);
                runtime.stop();
            }
            struct stat rootStat {};
            require(lstat(QFile::encodeName(mediaRoot).constData(), &rootStat) == 0, "Missing media root stat");
            const auto updated = capture(corePath, mediaRoot, dstRel);
            const auto rows = coreSql(profile, generation,
                "SELECT s.capture_evidence, s.digest, w.whole, w.root_device, w.root_inode "
                "FROM identity i JOIN ops_binding_source s ON s.file_rid=i.rid "
                "JOIN ops_file_capture c ON c.file_rid=i.rid "
                "JOIN ops_binding_content w ON w.file_rid=i.rid AND w.version=c.version "
                "WHERE i.public_id=?1", {updated.placement.handle.file});
            require(!rows.empty() && std::ranges::all_of(rows, [&](const auto &r) {
                return r[0] == updated.capture.evidence && r[1] == publishedHex && r[2] == publishedHex
                    && r[3] == std::to_string(rootStat.st_dev) && r[4] == std::to_string(rootStat.st_ino);
            }), "Scanner-before-settlement recovery left ops_binding_source or ops_binding_content stale");
            require(subDir.entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                "Scanner-before-settlement recovery did not retire side directory");

            // Confirm persistence across a second restart and a forced rescan.
            {
                ScanRuntime verifyRestart(profile, generation);
                expect(lookup(verifyRestart.caller, raceWindow, {}, {}).decisions, 0, rt::SourceReason::LocalAlternative,
                    movedCap.placement.handle.file);
                verifyRestart.scan(mediaRoot, true);
                expect(lookup(verifyRestart.caller, raceWindow, {}, {}).decisions, 0, rt::SourceReason::LocalAlternative,
                    movedCap.placement.handle.file);
                verifyRestart.stop();
            }
        }

        // Interim stranger file scanned at the target path before the published inode returns must reconcile
        // capture, content proof, ops_binding_source, and SourceIndex for both proof-bearing and proofless scans.
        for (const bool withProof : {true, false}) {
            const QString prefix = withProof ? u"bounce-proof"_s : u"bounce-proofless"_s;
            const auto srcPath = media(subDir, prefix + u"-a.flac"_s);
            retag(srcPath, withProof ? "Bounce Proof Track" : "Bounce Proofless Track", "1", {});
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto orig = capture(corePath, mediaRoot, ("sub/" + prefix + "-a.flac").toStdString());
            const auto dstRel = ("sub/" + prefix + "-b.flac").toStdString();
            const auto dstPath = subDir.filePath(prefix + u"-b.flac"_s);
            require(QFile::rename(srcPath, dstPath), "Could not move bounce fixture");
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto movedCap = capture(corePath, mediaRoot, dstRel);
            const rt::SourceWindow bounceWindow{rt::SourceOccurrence{prefix.toStdString(), orig.capture.recording,
                rt::OccurrenceSource{orig.placement.handle.file, {}, orig.capture.track}, orig.edition}};
            std::int64_t intentId = 0;
            std::string strangerRecording;
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto editId = id("edit");
                const auto outcome = take(submit<d::CoreCommandOutcome>(*writer, ratingCommand(corePath, dstPath, editId, 88)));
                intentId = outcome.ratingTargets.front().id;
                const auto attemptId = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptId,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot.toStdString());
                require(stage.has_value(), "Could not prepare bounce rating mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare bounce publication");
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish bounce file");
                const auto saved = area + u"/saved-"_s + prefix;
                const auto stranger = media(QDir(area), u"stranger-"_s + prefix + u".flac"_s);
                retag(stranger, "Independent Interim Capture", "8", {});
                require(QFile::rename(dstPath, saved) && QFile::rename(stranger, dstPath),
                    "Could not swap interim stranger into bounce target");
                runScannerCapture(*writer, dstPath, dstRel, withProof);
                strangerRecording = capture(corePath, mediaRoot, dstRel).capture.recording;
                require(QFile::rename(dstPath, stranger) && QFile::rename(saved, dstPath),
                    "Could not restore published inode for bounce recovery");
            }
            const auto publishedHex = digest(dstPath).toHex().toStdString();
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(QTest::qWaitFor([&] {
                    const auto rows = coreSql(profile, generation,
                        "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                        "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                        {std::to_string(intentId)});
                    return rows.size() == 1 && rows[0][0] == std::string("12") && rows[0][1] == std::string("1");
                }, 10000), "Bounce recovery did not settle Published");
                waitRatingIdle(runtime);
                expect(lookup(runtime.caller, bounceWindow, {}, {}).decisions, 0, rt::SourceReason::LocalAlternative,
                    movedCap.placement.handle.file);
                const auto updated = capture(corePath, mediaRoot, dstRel);
                require(updated.capture.recording != strangerRecording,
                    "Bounce reconciliation reused interim stranger recording");
                const auto rows = coreSql(profile, generation,
                    "SELECT s.capture_evidence, s.digest, w.whole FROM identity i "
                    "JOIN ops_binding_source s ON s.file_rid=i.rid "
                    "JOIN ops_file_capture c ON c.file_rid=i.rid "
                    "JOIN ops_binding_content w ON w.file_rid=i.rid AND w.version=c.version "
                    "WHERE i.public_id=?1", {updated.placement.handle.file});
                require(!rows.empty() && std::ranges::all_of(rows, [&](const auto &r) {
                    return r[0] == updated.capture.evidence && r[1] == publishedHex && r[2] == publishedHex;
                }), "Bounce reconciliation left ops_binding_source or ops_binding_content stale");
                const auto sel = take(take(d::CoreStore::open(corePath)).ratingSelection(dstPath.toStdString()));
                require(sel && sel->recording == orig.capture.recording,
                    "Bounce reconciliation broke ratingSelection on restored published file");
                runtime.scan(mediaRoot, true);
                expect(lookup(runtime.caller, bounceWindow, {}, {}).decisions, 0, rt::SourceReason::LocalAlternative,
                    movedCap.placement.handle.file);
                runtime.stop();
            }
        }

        // Plain unmoved FLAC with zero ops_binding_source rows: interim stranger bounce in both scanner
        // orders (recaptureOutput=false and recaptureOutput=true), for both unpositioned and positioned files,
        // must reconcile the original authorized recording and track/edition instead of minting a third identity.
        struct PlainCapture {
            std::string file;
            std::string recording;
            std::optional<std::string> track;
            std::optional<std::string> edition;
        };
        const auto readPlainCapture = [&](const QString &root, std::string_view rel) -> PlainCapture {
            const auto reader = take(d::CoreStore::open(corePath));
            const auto token = take(reader.fileRoot(root.toStdString()));
            require(token.has_value(), "Missing root for plain capture read");
            const auto placed = take(reader.filePlacement(token->root, rel));
            require(placed.has_value(), "Missing placement for plain capture read");
            const auto cap = take(reader.currentFileCapture(placed->handle.file));
            require(cap.has_value(), "Missing current capture for plain capture read");
            std::optional<std::string> edition;
            if (cap->track) {
                const auto held = take(reader.find(*cap->track));
                require(held && held->release, "Captured track has no held edition");
                edition = *held->release;
            }
            return {placed->handle.file, cap->recording, cap->track, std::move(edition)};
        };
        for (const bool positioned : {false, true}) {
            for (const bool recaptureOutput : {false, true}) {
                const QString tag = QStringLiteral("plain-bounce-%1-%2")
                    .arg(positioned ? u"pos"_s : u"unpos"_s, recaptureOutput ? u"recap"_s : u"norecap"_s);
                const auto relPath = ("sub/" + tag + ".flac").toStdString();
                const auto targetPath = subDir.filePath(tag + u".flac"_s);
                media(subDir, tag + u".flac"_s);
                if (positioned) {
                    const auto title = ("Plain Bounce Positioned " + tag).toStdString();
                    retag(targetPath, title.c_str(), "1", {});
                } else {
                    TagLib::FileRef ref(QFile::encodeName(targetPath).constData(), false);
                    require(!ref.isNull(), "Could not open unpositioned plain-bounce fixture");
                    TagLib::PropertyMap props;
                    const auto title = ("Plain Bounce Unpositioned " + tag).toStdString();
                    props.insert("TITLE", TagLib::String(title.c_str(), TagLib::String::UTF8));
                    props.insert("ALBUM", TagLib::String("Fixture Album"));
                    props.insert("ARTIST", TagLib::String("Fixture Artist"));
                    props.insert("TRACKNUMBER", TagLib::String("1"));
                    require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                        "Could not write unpositioned plain-bounce tags");
                }
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.scan(mediaRoot);
                    runtime.stop();
                }
                const auto original = readPlainCapture(mediaRoot, relPath);
                require(positioned == original.track.has_value(),
                    "Plain-bounce fixture track positioning did not match case");
                const auto sourceCountBefore = coreSql(profile, generation,
                    "SELECT count(*) FROM ops_binding_source s JOIN identity i ON i.rid=s.file_rid WHERE i.public_id=?1",
                    {original.file});
                require(sourceCountBefore.size() == 1 && sourceCountBefore[0][0] == std::string("0"),
                    "Plain-bounce fixture unexpectedly had ops_binding_source rows");
                const rt::SourceWindow origWindow{rt::SourceOccurrence{tag.toStdString(), original.recording,
                    rt::OccurrenceSource{original.file, {}, original.track}, original.edition}};

                std::int64_t intentId = 0;
                std::string editId;
                std::string strangerRecording;
                std::string thirdRecording;
                {
                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    editId = id("edit");
                    const auto outcome = take(submit<d::CoreCommandOutcome>(*writer, ratingCommand(corePath, targetPath, editId, 87)));
                    require(outcome.ratingTargets.size() == 1 && outcome.ratingTargets.front().state == d::RatingIntentState::Pending,
                        "Plain-bounce intent was not pending");
                    intentId = outcome.ratingTargets.front().id;
                    const auto attemptId = id("edit");
                    take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptId,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                    auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot.toStdString());
                    require(stage.has_value(), "Could not prepare plain-bounce rating mirror");
                    auto pub = scanner::RatingFilePublication::prepare(*stage);
                    require(pub.has_value(), "Could not prepare plain-bounce publication");
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                    }));
                    require(pub->publish() == scanner::RatingFilePublication::State::Published,
                        "Could not publish plain-bounce fixture");
                    const auto saved = area + u"/saved-"_s + tag + u".flac"_s;
                    const auto stranger = media(QDir(area), u"stranger-"_s + tag + u".flac"_s);
                    retag(stranger, "Different Plain Bounce Song", "7", {});
                    require(QFile::rename(targetPath, saved) && QFile::rename(stranger, targetPath),
                        "Could not swap stranger into plain-bounce target");
                    runScannerCapture(*writer, targetPath, relPath, false);
                    strangerRecording = readPlainCapture(mediaRoot, relPath).recording;
                    require(strangerRecording != original.recording,
                        "Stranger scan did not detach from original recording");
                    require(QFile::rename(targetPath, stranger) && QFile::rename(saved, targetPath),
                        "Could not restore published output for plain-bounce recovery");
                    if (recaptureOutput) {
                        runScannerCapture(*writer, targetPath, relPath, false);
                        thirdRecording = readPlainCapture(mediaRoot, relPath).recording;
                        require(thirdRecording != original.recording && thirdRecording != strangerRecording,
                            "Recaptured output did not mint an interim third recording before recovery");
                    }
                }
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    require(QTest::qWaitFor([&] {
                        const auto rows = coreSql(profile, generation,
                            "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                            "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                            {std::to_string(intentId)});
                        return rows.size() == 1 && rows[0][0] == std::string("12") && rows[0][1] == std::string("1");
                    }, 10000), "Plain-bounce recovery did not settle Published (" + tag.toStdString() + ")");
                    waitRatingIdle(runtime);
                    require(subDir.entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                        "Plain-bounce recovery did not retire side directory");
                    const auto recovered = readPlainCapture(mediaRoot, relPath);
                    require(recovered.recording == original.recording
                        && recovered.track == original.track
                        && recovered.edition == original.edition,
                        "Plain-bounce recovery lost original recording or edition (" + tag.toStdString() + ")");
                    const auto origRecLink = coreSql(profile, generation,
                        "SELECT k.state FROM link_key k JOIN identity i ON i.rid=k.from_rid "
                        "WHERE i.public_id=?1 AND k.relation='file-of' AND k.to_term=?2",
                        {original.file, original.recording});
                    require(origRecLink.size() == 1 && origRecLink[0][0] == std::string("3"),
                        "Plain-bounce recovery did not reactivate original recording file-of link");
                    if (original.track) {
                        const auto origTrackLink = coreSql(profile, generation,
                            "SELECT k.state FROM link_key k JOIN identity i ON i.rid=k.from_rid "
                            "WHERE i.public_id=?1 AND k.relation='file-of' AND k.to_term=?2",
                            {original.file, *original.track});
                        require(origTrackLink.size() == 1 && origTrackLink[0][0] == std::string("3"),
                            "Plain-bounce recovery did not reactivate original track file-of link");
                    }
                    const auto strangerLink = coreSql(profile, generation,
                        "SELECT k.state FROM link_key k JOIN identity i ON i.rid=k.from_rid "
                        "WHERE i.public_id=?1 AND k.relation='file-of' AND k.to_term=?2",
                        {original.file, strangerRecording});
                    require(strangerLink.size() == 1 && strangerLink[0][0] == std::string("0"),
                        "Plain-bounce recovery left stranger recording file-of link active");
                    if (!thirdRecording.empty()) {
                        const auto thirdLink = coreSql(profile, generation,
                            "SELECT k.state FROM link_key k JOIN identity i ON i.rid=k.from_rid "
                            "WHERE i.public_id=?1 AND k.relation='file-of' AND k.to_term=?2",
                            {original.file, thirdRecording});
                        require(thirdLink.size() == 1 && thirdLink[0][0] == std::string("0"),
                            "Plain-bounce recovery left interim third recording file-of link active");
                        require(coreSql(profile, generation,
                            "SELECT count(*) FROM ops_source_group WHERE canonical=?1", {thirdRecording})[0][0] == std::string("0"),
                            "Plain-bounce recovery left interim third recording in ops_source_group");
                    }
                    require(coreSql(profile, generation,
                        "SELECT count(*) FROM ops_source_group WHERE canonical=?1", {original.recording})[0][0] == std::string("1"),
                        "Plain-bounce recovery did not restore original recording in ops_source_group");
                    require(coreSql(profile, generation,
                        "SELECT count(*) FROM ops_binding_source s JOIN identity i ON i.rid=s.file_rid WHERE i.public_id=?1",
                        {original.file})[0][0] == std::string("0"),
                        "Plain-bounce recovery unexpectedly created ops_binding_source rows");
                    expect(lookup(runtime.caller, origWindow, {}, {}).decisions, 0, rt::SourceReason::Original,
                        original.file);

                    // Forced rescan and subsequent native rating must remain on the original recording.
                    runtime.scan(mediaRoot, true);
                    const auto rescanned = readPlainCapture(mediaRoot, relPath);
                    require(rescanned.recording == original.recording
                        && rescanned.track == original.track,
                        "Forced rescan after plain-bounce recovery drifted from original recording");
                    expect(lookup(runtime.caller, origWindow, {}, {}).decisions, 0, rt::SourceReason::Original,
                        original.file);
                    const auto [followEdit, followState] = rateThroughRuntime(runtime, corePath, targetPath, 90);
                    require(followState == d::RatingIntentState::Published,
                        "Subsequent rating after plain-bounce recovery did not settle Published");
                    const auto actRec = coreSql(profile, generation,
                        "SELECT recording FROM ops_rating_act WHERE edit=?1", {followEdit});
                    require(actRec.size() == 1 && actRec[0][0] == original.recording,
                        "Subsequent rating after plain-bounce recovery targeted a different recording");
                    runtime.stop();
                }
            }
        }

        // Negative control: independent retraction of the original recording's file-of link before recovery
        // must not be overridden by reconciliation; settlement refuses Published and preserves the journal.
        {
            const auto relPath = std::string("sub/plain-independent-retract.flac");
            const auto targetPath = subDir.filePath(u"plain-independent-retract.flac"_s);
            media(subDir, u"plain-independent-retract.flac"_s);
            retag(targetPath, "Independent Retraction Control", "1", {});
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto original = capture(corePath, mediaRoot, relPath);
            std::int64_t intentId = 0;
            std::string attemptId;
            std::string backupPath;
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto install = take(take(d::CoreStore::open(corePath)).installation());
                const auto outcome = take(submit<d::CoreCommandOutcome>(*writer, ratingCommand(corePath, targetPath, id("edit"), 87)));
                intentId = outcome.ratingTargets.front().id;
                attemptId = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptId,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot.toStdString());
                require(stage.has_value(), "Could not prepare independent-retraction fixture");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare independent-retraction publication");
                backupPath = pub->originalBackupPath();
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish independent-retraction fixture");
                const auto heads = take(take(d::CoreStore::open(corePath)).linkHeads(
                    {original.placement.handle.file, "file-of", d::EntityTarget{original.capture.recording}}));
                require(heads.heads.ids.size() == 1, "Expected single accepted file-of head");
                write(*writer, id("edit"), {link(id("link"), install.writerOrigin,
                    original.placement.handle.file, "file-of", original.capture.recording, "retracted", heads.heads.ids.front())});
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                waitRatingIdle(runtime);
                const auto rows = coreSql(profile, generation,
                    "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                    "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                    {std::to_string(intentId)});
                require(rows.size() == 1 && rows[0][0] == std::string("0") && rows[0][1] == std::string("0"),
                    "Settlement acknowledged Published despite an independent retraction of original recording");
                require(QFileInfo::exists(QFile::decodeName(backupPath.c_str())),
                    "Refused settlement retired recovery original after independent retraction");
                runtime.stop();
            }
            // Close out the negative-control journal and staging directory before subsequent fixtures.
            if (!backupPath.empty()) unlink(backupPath.c_str());
            for (const auto &side : subDir.entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden))
                QDir(subDir.filePath(side)).removeRecursively();
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                take(await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                    take(writer->settleRatingPublication(writer->aliveToken(), intentId, attemptId,
                        d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), true));
                }));
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->finishRatingCleanup(writer->aliveToken(), intentId, attemptId, std::move(reply)));
                }));
            }
        }

        // Same-millisecond independent file-of retraction followed by a replacement scanner capture
        // must never be reattached by recovery; exact scanner retraction revision ownership is required.
        {
            const auto relPath = std::string("sub/same-ms-independent-retract.flac");
            const auto targetPath = subDir.filePath(u"same-ms-independent-retract.flac"_s);
            media(subDir, u"same-ms-independent-retract.flac"_s);
            retag(targetPath, "Same Millisecond Retraction Track", "1", {});
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto original = readPlainCapture(mediaRoot, relPath);
            require(original.track.has_value(), "Expected positioned capture for same-millisecond retraction test");
            std::int64_t intentId = 0;
            std::string attemptId;
            std::string backupPath;
            const std::int64_t targetAt = QDateTime::currentMSecsSinceEpoch() + 600000;
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto install = take(take(d::CoreStore::open(corePath)).installation());
                const auto outcome = take(submit<d::CoreCommandOutcome>(*writer, ratingCommand(corePath, targetPath, id("edit"), 87)));
                intentId = outcome.ratingTargets.front().id;
                attemptId = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptId,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot.toStdString());
                require(stage.has_value(), "Could not prepare same-millisecond retraction fixture");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare same-millisecond retraction publication");
                backupPath = pub->originalBackupPath();
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish same-millisecond retraction fixture");
                const auto heads = take(take(d::CoreStore::open(corePath)).linkHeads(
                    {original.file, "file-of", d::EntityTarget{original.recording}}));
                require(heads.heads.ids.size() == 1, "Expected single accepted file-of head");
                m::Value::Array parents;
                parents.push_back(text(heads.heads.ids.front()));
                write(*writer, id("edit"), {record(m::RecordKind::Link, id("link"), {
                    {"origin", text(install.writerOrigin)}, {"from", text(original.file)},
                    {"relation", text("file-of")}, {"to", text(original.recording)},
                    {"state", text("retracted")}, {"at", number(static_cast<std::uint64_t>(targetAt))},
                    {"supersedes", {std::move(parents)}}})});
                const auto retractedState = coreSql(profile, generation,
                    "SELECT k.state FROM link_key k JOIN identity i ON i.rid=k.from_rid "
                    "WHERE i.public_id=?1 AND k.relation='file-of' AND k.to_term=?2",
                    {original.file, original.recording});
                require(retractedState.size() == 1 && retractedState[0][0] == std::string("0"),
                    "Independent same-millisecond retraction did not deactivate file-of head");
            }
            // Pin prior observed_at to targetAt - 1 so the replacement capture commits at exact timestamp targetAt.
            {
                const auto dbPath = QDir(QString::fromStdString(profile.profile().data)).filePath(
                    u"generations/"_s + QString::fromStdString(generation.text()) + u"/core.sqlite"_s);
                sqlite3 *raw = nullptr;
                require(sqlite3_open_v2(QFile::encodeName(dbPath).constData(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK,
                    "Cannot open Core SQLite to align replacement capture timestamp");
                const auto closeDb = qScopeGuard([&] { sqlite3_close(raw); });
                sqlite3_stmt *stmt = nullptr;
                require(sqlite3_prepare_v2(raw,
                    "UPDATE ops_file_capture SET observed_at=?1 WHERE file_rid=(SELECT rid FROM identity WHERE public_id=?2)",
                    -1, &stmt, nullptr) == SQLITE_OK, sqlite3_errmsg(raw));
                const auto finalize = qScopeGuard([&] { sqlite3_finalize(stmt); });
                require(sqlite3_bind_int64(stmt, 1, targetAt - 1) == SQLITE_OK
                    && sqlite3_bind_text(stmt, 2, original.file.data(), static_cast<int>(original.file.size()), SQLITE_TRANSIENT) == SQLITE_OK
                    && sqlite3_step(stmt) == SQLITE_DONE
                    && sqlite3_changes(raw) == 1, "Failed to pin prior observed_at for same-millisecond test");
            }
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto saved = area + u"/saved-same-ms.flac"_s;
                const auto stranger = media(QDir(area), u"stranger-same-ms.flac"_s);
                retag(stranger, "Same Millisecond Stranger", "8", {});
                require(QFile::rename(targetPath, saved) && QFile::rename(stranger, targetPath),
                    "Could not swap stranger for same-millisecond test");
                runScannerCapture(*writer, targetPath, relPath, false);
                const auto after = coreSql(profile, generation,
                    "SELECT c.observed_at, c.recording FROM ops_file_capture c JOIN identity i ON i.rid=c.file_rid WHERE i.public_id=?1",
                    {original.file});
                require(after.size() == 1 && after[0][0] == std::to_string(targetAt) && after[0][1] != original.recording,
                    "Replacement scanner capture did not share the exact millisecond timestamp with independent retraction");
                require(QFile::rename(targetPath, stranger) && QFile::rename(saved, targetPath),
                    "Could not restore published output for same-millisecond test");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                waitRatingIdle(runtime);
                const auto rows = coreSql(profile, generation,
                    "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                    "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                    {std::to_string(intentId)});
                require(rows.size() == 1 && rows[0][0] == std::string("0") && rows[0][1] == std::string("0"),
                    "Recovery settled Published across a same-millisecond independent file-of retraction");
                const auto origState = coreSql(profile, generation,
                    "SELECT k.state FROM link_key k JOIN identity i ON i.rid=k.from_rid "
                    "WHERE i.public_id=?1 AND k.relation='file-of' AND k.to_term=?2",
                    {original.file, original.recording});
                require(origState.size() == 1 && origState[0][0] == std::string("0"),
                    "Recovery reversed a same-millisecond independent file-of retraction");
                require(QFileInfo::exists(QFile::decodeName(backupPath.c_str())),
                    "Refused same-millisecond recovery retired side/original");
                runtime.stop();
            }
            if (!backupPath.empty()) unlink(backupPath.c_str());
            for (const auto &side : subDir.entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden))
                QDir(subDir.filePath(side)).removeRecursively();
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                take(await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                    take(writer->settleRatingPublication(writer->aliveToken(), intentId, attemptId,
                        d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), true));
                }));
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->finishRatingCleanup(writer->aliveToken(), intentId, attemptId, std::move(reply)));
                }));
            }
        }

        // Retargeting a positioned track's plays-recording link to an unrelated recording before settlement
        // must refuse Published and preserve both the independent edit and side/original.
        {
            const auto relPath = std::string("sub/retarget-play-a.flac");
            const auto otherRelPath = std::string("sub/retarget-play-b.flac");
            const auto targetPath = subDir.filePath(u"retarget-play-a.flac"_s);
            const auto otherPath = subDir.filePath(u"retarget-play-b.flac"_s);
            media(subDir, u"retarget-play-a.flac"_s);
            retag(targetPath, "Retarget Play Original", "1", {});
            media(subDir, u"retarget-play-b.flac"_s);
            retag(otherPath, "Retarget Play Unrelated B", "2", {});
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto original = readPlainCapture(mediaRoot, relPath);
            const auto other = readPlainCapture(mediaRoot, otherRelPath);
            require(original.track.has_value() && other.recording != original.recording,
                "Expected distinct positioned track and unrelated recording B for retarget test");
            std::int64_t intentId = 0;
            std::string attemptId;
            std::string backupPath;
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto install = take(take(d::CoreStore::open(corePath)).installation());
                const auto outcome = take(submit<d::CoreCommandOutcome>(*writer, ratingCommand(corePath, targetPath, id("edit"), 87)));
                intentId = outcome.ratingTargets.front().id;
                attemptId = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptId,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot.toStdString());
                require(stage.has_value(), "Could not prepare plays-recording retarget fixture");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare plays-recording retarget publication");
                backupPath = pub->originalBackupPath();
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish plays-recording retarget fixture");
                const auto playHeads = take(take(d::CoreStore::open(corePath)).linkHeads(
                    {*original.track, "plays-recording", d::EntityTarget{original.recording}}));
                require(playHeads.heads.ids.size() == 1, "Expected single accepted plays-recording head");
                write(*writer, id("edit"), {
                    link(id("link"), install.writerOrigin, *original.track, "plays-recording",
                        original.recording, "retracted", playHeads.heads.ids.front()),
                    link(id("link"), install.writerOrigin, *original.track, "plays-recording",
                        other.recording, "accepted")});
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                waitRatingIdle(runtime);
                const auto rows = coreSql(profile, generation,
                    "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                    "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                    {std::to_string(intentId)});
                require(rows.size() == 1 && rows[0][0] == std::string("0") && rows[0][1] == std::string("0"),
                    "Settlement acknowledged Published despite retargeted plays-recording link");
                const auto edges = coreSql(profile, generation,
                    "SELECT k.to_term, k.state FROM link_key k JOIN identity t ON t.rid=k.from_rid "
                    "WHERE t.public_id=?1 AND k.relation='plays-recording' ORDER BY k.state",
                    {*original.track});
                require(edges.size() == 2 && edges[0][0] == original.recording && edges[0][1] == std::string("0")
                    && edges[1][0] == other.recording && edges[1][1] == std::string("3"),
                    "Settlement altered independent plays-recording retarget edit");
                require(QFileInfo::exists(QFile::decodeName(backupPath.c_str())),
                    "Refused retarget settlement retired side/original");
                runtime.stop();
            }
            if (!backupPath.empty()) unlink(backupPath.c_str());
            for (const auto &side : subDir.entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden))
                QDir(subDir.filePath(side)).removeRecursively();
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                take(await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                    take(writer->settleRatingPublication(writer->aliveToken(), intentId, attemptId,
                        d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), true));
                }));
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->finishRatingCleanup(writer->aliveToken(), intentId, attemptId, std::move(reply)));
                }));
            }
        }

        // Ordinary rating on a scanner-retained track after removing DISCNUMBER must settle Published,
        // retire side/original, keep playback Original, and support subsequent ratings.
        {
            const auto relPath = std::string("sub/retained-disc-loss.flac");
            const auto targetPath = subDir.filePath(u"retained-disc-loss.flac"_s);
            media(subDir, u"retained-disc-loss.flac"_s);
            retag(targetPath, "Retained Track Disc Loss", "1", {});
            {
                TagLib::FileRef ref(QFile::encodeName(targetPath).constData(), false);
                require(!ref.isNull(), "Could not open retained-track fixture for initial rating tag");
                auto props = ref.file()->properties();
                props.replace("RATING", TagLib::StringList("85"));
                props.replace("FMPS_RATING", TagLib::StringList("0.85"));
                require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                    "Could not write initial rating on retained-track fixture");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto initial = capture(corePath, mediaRoot, relPath);
            require(initial.capture.track.has_value() && !initial.edition.empty(),
                "Retained-track fixture lacked initial positioned track");
            {
                TagLib::FileRef ref(QFile::encodeName(targetPath).constData(), false);
                require(!ref.isNull(), "Could not open retained-track fixture to strip DISCNUMBER");
                auto props = ref.file()->properties();
                props.erase("DISCNUMBER");
                require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                    "Could not remove DISCNUMBER from retained-track fixture");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot, true);
                const auto afterLoss = capture(corePath, mediaRoot, relPath);
                require(afterLoss.capture.recording == initial.capture.recording
                    && afterLoss.capture.track == initial.capture.track
                    && afterLoss.capture.evidence != initial.capture.evidence,
                    "Forced scan after DISCNUMBER removal did not retain track while advancing evidence");
                const rt::SourceWindow retainedWindow{rt::SourceOccurrence{"retained-disc-loss",
                    initial.capture.recording, rt::OccurrenceSource{initial.placement.handle.file, {},
                    initial.capture.track}, initial.edition}};

                const auto [edit1, state1] = rateThroughRuntime(runtime, corePath, targetPath, 87);
                require(state1 == d::RatingIntentState::Published,
                    "Ordinary rating after DISCNUMBER removal did not settle Published");
                const auto row1 = coreSql(profile, generation,
                    "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                    "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.edit=?1", {edit1});
                require(row1.size() == 1 && row1[0][0] == std::string("12") && row1[0][1] == std::string("1"),
                    "Ordinary rating after DISCNUMBER removal did not record Published (12, 1)");
                require(subDir.entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                    "Ordinary rating after DISCNUMBER removal did not retire side/original");
                {
                    TagLib::FileRef ref(QFile::encodeName(targetPath).constData(), false);
                    require(!ref.isNull() && ref.file()->properties().value("RATING") == TagLib::StringList("87"),
                        "Ordinary rating after DISCNUMBER removal did not write RATING=87");
                }
                const auto afterRate1 = capture(corePath, mediaRoot, relPath);
                require(afterRate1.capture.recording == initial.capture.recording
                    && afterRate1.capture.track == initial.capture.track,
                    "Ordinary rating after DISCNUMBER removal lost retained recording or track");
                expect(lookup(runtime.caller, retainedWindow, {}, {}).decisions, 0, rt::SourceReason::Original,
                    initial.placement.handle.file);

                const auto [edit2, state2] = rateThroughRuntime(runtime, corePath, targetPath, 90);
                require(state2 == d::RatingIntentState::Published,
                    "Subsequent rating after DISCNUMBER removal did not settle Published");
                const auto act2 = coreSql(profile, generation,
                    "SELECT recording FROM ops_rating_act WHERE edit=?1", {edit2});
                require(act2.size() == 1 && act2[0][0] == initial.capture.recording,
                    "Subsequent rating after DISCNUMBER removal drifted from original recording");
                {
                    TagLib::FileRef ref(QFile::encodeName(targetPath).constData(), false);
                    require(!ref.isNull() && ref.file()->properties().value("RATING") == TagLib::StringList("90"),
                        "Subsequent rating after DISCNUMBER removal did not write RATING=90");
                }
                runtime.stop();
            }
        }

        // Temporarily unavailable scan root returning between publication and settlement must not settle
        // Published or retire side/original until an available scan clears ops_file_root_unavailable.
        {
            const auto unavailRoot = area + u"/unavail-root"_s;
            const auto awayRoot = area + u"/unavail-root-away"_s;
            require(QDir().mkpath(unavailRoot), "Missing unavailable-root fixture directory");
            const auto unavailFile = media(QDir(unavailRoot), u"track.flac"_s);
            retag(unavailFile, "Unavailable Root Track", "1", {});
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(unavailRoot);
                runtime.stop();
            }
            const auto original = capture(corePath, unavailRoot, "track.flac");
            const rt::SourceWindow unavailWindow{rt::SourceOccurrence{"unavail-root", original.capture.recording,
                rt::OccurrenceSource{original.placement.handle.file, {}, original.capture.track}, original.edition}};
            std::int64_t intentId = 0;
            std::string backupPath;
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                    ratingCommand(corePath, unavailFile, id("edit"), 87)));
                intentId = outcome.ratingTargets.front().id;
                const auto attemptId = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptId,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot.toStdString());
                require(stage.has_value(), "Could not prepare unavailable-root rating mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare unavailable-root publication");
                backupPath = pub->originalBackupPath();
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish unavailable-root fixture");
                require(QDir().rename(unavailRoot, awayRoot), "Could not move unavailable root away");
                const auto scan = take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{id("edit"),
                    d::BeginFileScan{unavailRoot.toStdString()}, {}}));
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{id("edit"),
                    d::FinishFileScan{*scan.fileScan, false, ScanRootAvailability::Unavailable, {}}, {}}));
                require(QDir().rename(awayRoot, unavailRoot), "Could not restore unavailable root directory");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                waitRatingIdle(runtime);
                const auto beforeScan = coreSql(profile, generation,
                    "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                    "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                    {std::to_string(intentId)});
                require(beforeScan.size() == 1 && beforeScan[0][0] == std::string("0") && beforeScan[0][1] == std::string("0"),
                    "Settlement acknowledged Published while scan root remained unavailable");
                require(QFileInfo::exists(QFile::decodeName(backupPath.c_str())),
                    "Recovery retired side/original while scan root remained unavailable");
                require(coreSql(profile, generation,
                    "SELECT count(*) FROM ops_file_root_unavailable u JOIN ops_file_root r ON r.root=u.root "
                    "WHERE r.absolute_path=?1", {unavailRoot.toStdString()})[0][0] == std::string("1"),
                    "Expected ops_file_root_unavailable to remain set before an available scan");
                expect(lookup(runtime.caller, unavailWindow, {}, {}).decisions, 0, rt::SourceReason::Unavailable, "");
                require(!take(take(d::CoreStore::open(corePath)).ratingSelection(unavailFile.toStdString())).has_value(),
                    "Unavailable root remained selectable for rating before an available scan");
                require(std::ranges::none_of(runtime.notices, [](const QString &msg) {
                    return msg.contains(QChar(0x2014));
                }), "Unavailable-root notice contained an em-dash");

                // Completing an available scan clears ops_file_root_unavailable and wakes rating recovery.
                runtime.scan(unavailRoot);
                require(QTest::qWaitFor([&] {
                    const auto rows = coreSql(profile, generation,
                        "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                        "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                        {std::to_string(intentId)});
                    return rows.size() == 1 && rows[0][0] == std::string("12") && rows[0][1] == std::string("1");
                }, 10000), "Available root scan did not settle deferred Published journal");
                waitRatingIdle(runtime);
                require(QDir(unavailRoot).entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                    "Deferred recovery after available scan did not retire side directory");
                require(coreSql(profile, generation,
                    "SELECT count(*) FROM ops_file_root_unavailable u JOIN ops_file_root r ON r.root=u.root "
                    "WHERE r.absolute_path=?1", {unavailRoot.toStdString()})[0][0] == std::string("0"),
                    "Available scan did not clear ops_file_root_unavailable");
                expect(lookup(runtime.caller, unavailWindow, {}, {}).decisions, 0, rt::SourceReason::Original,
                    original.placement.handle.file);
                const auto [nextEdit, nextState] = rateThroughRuntime(runtime, corePath, unavailFile, 90);
                require(nextState == d::RatingIntentState::Published,
                    "Subsequent rating after available root recovery did not settle Published");
                const auto nextAct = coreSql(profile, generation,
                    "SELECT recording FROM ops_rating_act WHERE edit=?1", {nextEdit});
                require(nextAct.size() == 1 && nextAct[0][0] == original.capture.recording,
                    "Subsequent rating after available root recovery targeted a different recording");
                runtime.stop();
            }
        }

        // Cross-root progress: a deferred journal on root A (whether from an unavailable root or an
        // independent retraction) must not starve native rating work on an independent available root B.
        {
            const auto rootA = area + u"/cross-root-a"_s;
            const auto awayA = area + u"/cross-root-a-away"_s;
            const auto rootB = area + u"/cross-root-b"_s;
            require(QDir().mkpath(rootA) && QDir().mkpath(rootB), "Missing cross-root fixture directories");
            const auto fileA = media(QDir(rootA), u"a.flac"_s);
            const auto fileB = media(QDir(rootB), u"b.flac"_s);
            retag(fileA, "Cross Root Track A", "1", {});
            retag(fileB, "Cross Root Track B", "2", {});
            for (const auto &target : {fileA, fileB}) {
                TagLib::FileRef ref(QFile::encodeName(target).constData(), false);
                require(!ref.isNull(), "Could not open cross-root fixture for initial rating");
                auto props = ref.file()->properties();
                props.replace("RATING", TagLib::StringList("85"));
                props.replace("FMPS_RATING", TagLib::StringList("0.85"));
                require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                    "Could not write initial rating on cross-root fixture");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(rootA);
                runtime.scan(rootB);
                runtime.stop();
            }
            const auto capA = capture(corePath, rootA, "a.flac");
            std::int64_t intentA = 0;
            std::string backupA;
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                    ratingCommand(corePath, fileA, id("edit"), 87)));
                intentA = outcome.ratingTargets.front().id;
                const auto attemptA = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptA,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentA, {}}, {}}));
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentA, attemptA, stageRoot.toStdString());
                require(stage.has_value(), "Could not prepare cross-root A mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare cross-root A publication");
                backupA = pub->originalBackupPath();
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish cross-root A fixture");
                require(QDir().rename(rootA, awayA), "Could not move cross-root A away");
                const auto scan = take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{id("edit"),
                    d::BeginFileScan{rootA.toStdString()}, {}}));
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{id("edit"),
                    d::FinishFileScan{*scan.fileScan, false, ScanRootAvailability::Unavailable, {}}, {}}));
                require(QDir().rename(awayA, rootA), "Could not restore cross-root A directory");
            }
            {
                ScanRuntime runtime(profile, generation);
                const auto [editB, stateB] = rateThroughRuntime(runtime, corePath, fileB, 91);
                require(stateB == d::RatingIntentState::Published,
                    "Unavailable root A starved native rating on independent available root B");
                const auto rowB = coreSql(profile, generation,
                    "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                    "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.edit=?1", {editB});
                require(rowB.size() == 1 && rowB[0][0] == std::string("12") && rowB[0][1] == std::string("1"),
                    "Root B rating did not settle Published (12, 1) while root A was unavailable");
                require(QDir(rootB).entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                    "Root B rating did not retire its side directory");
                {
                    TagLib::FileRef ref(QFile::encodeName(fileB).constData(), false);
                    require(!ref.isNull() && ref.file()->properties().value("RATING") == TagLib::StringList("91"),
                        "Root B physical tag did not update to 91 while root A was unavailable");
                }
                const auto rowAWhileUnavailable = coreSql(profile, generation,
                    "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                    "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                    {std::to_string(intentA)});
                require(rowAWhileUnavailable.size() == 1 && rowAWhileUnavailable[0][0] == std::string("0")
                    && rowAWhileUnavailable[0][1] == std::string("0")
                    && QFileInfo::exists(QFile::decodeName(backupA.c_str())),
                    "Root A did not remain deferred with side/original intact while unavailable");

                // Scanning root A available must unblock and settle A cleanly.
                runtime.scan(rootA);
                require(QTest::qWaitFor([&] {
                    const auto rows = coreSql(profile, generation,
                        "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                        "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                        {std::to_string(intentA)});
                    return rows.size() == 1 && rows[0][0] == std::string("12") && rows[0][1] == std::string("1");
                }, 10000), "Available scan of root A did not settle deferred journal after root B completed");
                waitRatingIdle(runtime);
                require(QDir(rootA).entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                    "Settled root A journal did not retire side/original");
                runtime.stop();
            }

            // A journal blocked by an independent retraction on root A must also not starve root B.
            std::int64_t blockedIntentA = 0;
            std::string blockedAttemptA;
            std::string blockedBackupA;
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto install = take(take(d::CoreStore::open(corePath)).installation());
                const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                    ratingCommand(corePath, fileA, id("edit"), 89)));
                blockedIntentA = outcome.ratingTargets.front().id;
                blockedAttemptA = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{blockedAttemptA,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, blockedIntentA, {}}, {}}));
                auto stage = scanner::prepareCoreRatingMirror(corePath, blockedIntentA, blockedAttemptA, stageRoot.toStdString());
                require(stage.has_value(), "Could not prepare retracted cross-root A mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare retracted cross-root A publication");
                blockedBackupA = pub->originalBackupPath();
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish retracted cross-root A fixture");
                const auto heads = take(take(d::CoreStore::open(corePath)).linkHeads(
                    {capA.placement.handle.file, "file-of", d::EntityTarget{capA.capture.recording}}));
                require(heads.heads.ids.size() == 1, "Expected single accepted file-of head on cross-root A");
                write(*writer, id("edit"), {link(id("link"), install.writerOrigin,
                    capA.placement.handle.file, "file-of", capA.capture.recording, "retracted", heads.heads.ids.front())});
            }
            {
                ScanRuntime runtime(profile, generation);
                const auto [editB2, stateB2] = rateThroughRuntime(runtime, corePath, fileB, 95);
                require(stateB2 == d::RatingIntentState::Published,
                    "Independent-retraction blocked journal on root A starved rating on root B");
                const auto rowB2 = coreSql(profile, generation,
                    "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                    "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.edit=?1", {editB2});
                require(rowB2.size() == 1 && rowB2[0][0] == std::string("12") && rowB2[0][1] == std::string("1"),
                    "Root B rating did not settle Published (12, 1) while root A was retraction-blocked");
                {
                    TagLib::FileRef ref(QFile::encodeName(fileB).constData(), false);
                    require(!ref.isNull() && ref.file()->properties().value("RATING") == TagLib::StringList("95"),
                        "Root B physical tag did not update to 95 while root A was retraction-blocked");
                }
                const auto rowABlocked = coreSql(profile, generation,
                    "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                    "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                    {std::to_string(blockedIntentA)});
                require(rowABlocked.size() == 1 && rowABlocked[0][0] == std::string("0")
                    && rowABlocked[0][1] == std::string("0")
                    && QFileInfo::exists(QFile::decodeName(blockedBackupA.c_str())),
                    "Retraction-blocked root A did not remain deferred with side/original intact");
                runtime.stop();
            }
            if (!blockedBackupA.empty()) unlink(blockedBackupA.c_str());
            for (const auto &side : QDir(rootA).entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden))
                QDir(QDir(rootA).filePath(side)).removeRecursively();
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                take(await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                    take(writer->settleRatingPublication(writer->aliveToken(), blockedIntentA, blockedAttemptA,
                        d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), true));
                }));
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->finishRatingCleanup(writer->aliveToken(), blockedIntentA, blockedAttemptA, std::move(reply)));
                }));
            }
        }

        // Adding an independent accepted file-of link to an unrelated recording before settlement
        // must refuse Published and preserve the independent edit, unsettled journal, and side/original.
        {
            const auto relPath = std::string("sub/competing-file-of-a.flac");
            const auto otherRelPath = std::string("sub/competing-file-of-b.flac");
            const auto targetPath = subDir.filePath(u"competing-file-of-a.flac"_s);
            const auto otherPath = subDir.filePath(u"competing-file-of-b.flac"_s);
            media(subDir, u"competing-file-of-a.flac"_s);
            retag(targetPath, "Competing FileOf Track A", "1", {});
            media(subDir, u"competing-file-of-b.flac"_s);
            retag(otherPath, "Competing FileOf Track B", "2", {});
            {
                TagLib::FileRef ref(QFile::encodeName(targetPath).constData(), false);
                require(!ref.isNull(), "Could not open competing file-of fixture for initial rating");
                auto props = ref.file()->properties();
                props.replace("RATING", TagLib::StringList("85"));
                props.replace("FMPS_RATING", TagLib::StringList("0.85"));
                require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                    "Could not write initial rating on competing file-of fixture");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto original = readPlainCapture(mediaRoot, relPath);
            const auto other = readPlainCapture(mediaRoot, otherRelPath);
            require(original.track.has_value() && other.recording != original.recording,
                "Expected distinct positioned track and unrelated recording B for competing file-of test");
            std::int64_t intentId = 0;
            std::string attemptId;
            std::string backupPath;
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto install = take(take(d::CoreStore::open(corePath)).installation());
                const auto outcome = take(submit<d::CoreCommandOutcome>(*writer, ratingCommand(corePath, targetPath, id("edit"), 87)));
                intentId = outcome.ratingTargets.front().id;
                attemptId = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptId,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot.toStdString());
                require(stage.has_value(), "Could not prepare competing file-of mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare competing file-of publication");
                backupPath = pub->originalBackupPath();
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish competing file-of fixture");
                write(*writer, id("edit"), {link(id("link"), install.writerOrigin,
                    original.file, "file-of", other.recording, "accepted")});
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                waitRatingIdle(runtime);
                const auto rows = coreSql(profile, generation,
                    "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                    "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                    {std::to_string(intentId)});
                require(rows.size() == 1 && rows[0][0] == std::string("0") && rows[0][1] == std::string("0"),
                    "Settlement acknowledged Published despite competing live file-of recording link");
                const auto edges = coreSql(profile, generation,
                    "SELECT k.to_term, k.state FROM link_key k JOIN identity f ON f.rid=k.from_rid "
                    "WHERE f.public_id=?1 AND k.relation='file-of' AND k.state=3 ORDER BY k.to_term",
                    {original.file});
                std::vector<std::string> expectedTargets{original.recording, other.recording, *original.track};
                std::ranges::sort(expectedTargets);
                require(edges.size() == 3
                    && edges[0][0] == expectedTargets[0]
                    && edges[1][0] == expectedTargets[1]
                    && edges[2][0] == expectedTargets[2],
                    "Settlement altered competing live file-of edges");
                require(QFileInfo::exists(QFile::decodeName(backupPath.c_str())),
                    "Refused competing file-of settlement retired side/original");
                require(!take(take(d::CoreStore::open(corePath)).ratingSelection(targetPath.toStdString())).has_value(),
                    "Ambiguous file with competing live file-of link remained selectable");
                runtime.stop();
            }
            if (!backupPath.empty()) unlink(backupPath.c_str());
            for (const auto &side : subDir.entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden))
                QDir(subDir.filePath(side)).removeRecursively();
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                take(await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                    take(writer->settleRatingPublication(writer->aliveToken(), intentId, attemptId,
                        d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), true));
                }));
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->finishRatingCleanup(writer->aliveToken(), intentId, attemptId, std::move(reply)));
                }));
            }
        }

        // Pre-existing or newly accepted same-as between tracks playing unrelated recordings must be
        // refused at selection, edit authorization, and the pre-publication fence before modifying disk bytes.
        {
            const auto relA = std::string("sub/aliased-tracks-a.flac");
            const auto relB = std::string("sub/aliased-tracks-b.flac");
            const auto pathA = subDir.filePath(u"aliased-tracks-a.flac"_s);
            const auto pathB = subDir.filePath(u"aliased-tracks-b.flac"_s);
            media(subDir, u"aliased-tracks-a.flac"_s);
            retag(pathA, "Aliased Track A", "1", {});
            media(subDir, u"aliased-tracks-b.flac"_s);
            retag(pathB, "Aliased Track B", "2", {});
            {
                TagLib::FileRef ref(QFile::encodeName(pathA).constData(), false);
                require(!ref.isNull(), "Could not open aliased-track A fixture for initial rating");
                auto props = ref.file()->properties();
                props.replace("RATING", TagLib::StringList("85"));
                props.replace("FMPS_RATING", TagLib::StringList("0.85"));
                require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                    "Could not write initial rating on aliased-track A fixture");
            }
            const auto fenceRelA = std::string("sub/aliased-fence-a.flac");
            const auto fenceRelB = std::string("sub/aliased-fence-b.flac");
            const auto fencePathA = subDir.filePath(u"aliased-fence-a.flac"_s);
            const auto fencePathB = subDir.filePath(u"aliased-fence-b.flac"_s);
            media(subDir, u"aliased-fence-a.flac"_s);
            retag(fencePathA, "Aliased Fence A", "1", {});
            media(subDir, u"aliased-fence-b.flac"_s);
            retag(fencePathB, "Aliased Fence B", "2", {});
            {
                TagLib::FileRef ref(QFile::encodeName(fencePathA).constData(), false);
                require(!ref.isNull(), "Could not open aliased-fence A fixture for initial rating");
                auto props = ref.file()->properties();
                props.replace("RATING", TagLib::StringList("85"));
                props.replace("FMPS_RATING", TagLib::StringList("0.85"));
                require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                    "Could not write initial rating on aliased-fence A fixture");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto capA = readPlainCapture(mediaRoot, relA);
            const auto capB = readPlainCapture(mediaRoot, relB);
            require(capA.track.has_value() && capB.track.has_value()
                && capA.recording != capB.recording && *capA.track != *capB.track,
                "Expected distinct positioned tracks and unrelated recordings for track-alias test");
            const auto staleSelection = take(take(d::CoreStore::open(corePath)).ratingSelection(pathA.toStdString()));
            require(staleSelection.has_value(), "Expected selectable file before track alias ambiguity");
            const auto bytesBeforeA = digest(pathA);
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto install = take(take(d::CoreStore::open(corePath)).installation());
                write(*writer, id("edit"), {link(id("link"), install.writerOrigin,
                    *capA.track, "same-as", *capB.track, "accepted")});
                require(!take(take(d::CoreStore::open(corePath)).ratingSelection(pathA.toStdString())).has_value(),
                    "Pre-existing track alias ambiguity remained selectable for rating");
                const auto rejected = submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{id("edit"),
                    d::EditLocalRating{*staleSelection, 123, {87u}}, {}});
                require(!rejected && rejected.error().code == d::CoreErrorCode::StaleRevision,
                    "Pre-existing track alias ambiguity was not rejected during rating authorization");
            }
            require(digest(pathA) == bytesBeforeA,
                "Rejected pre-existing track alias ambiguity modified FLAC bytes on disk");
            {
                TagLib::FileRef ref(QFile::encodeName(pathA).constData(), false);
                require(!ref.isNull() && ref.file()->properties().value("RATING") == TagLib::StringList("85"),
                    "Rejected pre-existing track alias ambiguity altered RATING tag");
            }
            require(coreSql(profile, generation,
                "SELECT count(*) FROM ops_rating_intent i JOIN identity f ON f.rid=i.file_rid WHERE f.public_id=?1",
                {capA.file})[0][0] == std::string("0"),
                "Rejected pre-existing track alias ambiguity created a rating intent");
            require(subDir.entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                "Rejected pre-existing track alias ambiguity left a staging directory");

            // Track alias ambiguity introduced after authorization must fail at the pre-publication fence
            // without running publication or altering bytes on disk.
            const auto fenceCapA = readPlainCapture(mediaRoot, fenceRelA);
            const auto fenceCapB = readPlainCapture(mediaRoot, fenceRelB);
            require(fenceCapA.track.has_value() && fenceCapB.track.has_value()
                && fenceCapA.recording != fenceCapB.recording && *fenceCapA.track != *fenceCapB.track,
                "Expected distinct positioned tracks for pre-publication fence alias test");
            const auto bytesBeforeFence = digest(fencePathA);
            std::int64_t fenceIntent = 0;
            std::string fenceAttempt;
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto install = take(take(d::CoreStore::open(corePath)).installation());
                const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                    ratingCommand(corePath, fencePathA, id("edit"), 87)));
                fenceIntent = outcome.ratingTargets.front().id;
                fenceAttempt = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{fenceAttempt,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, fenceIntent, {}}, {}}));
                auto stage = scanner::prepareCoreRatingMirror(corePath, fenceIntent, fenceAttempt, stageRoot.toStdString());
                require(stage.has_value(), "Could not prepare track-alias fence fixture");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare track-alias fence publication");
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                write(*writer, id("edit"), {link(id("link"), install.writerOrigin,
                    *fenceCapA.track, "same-as", *fenceCapB.track, "accepted")});
                bool publishCalled = false;
                const auto fenced = await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->fenceRatingPublication(writer->aliveToken(), stage->claim(), [&] {
                        publishCalled = true;
                        (void)pub->publish();
                    }, std::move(reply)));
                });
                require(!fenced && fenced.error().code == d::CoreErrorCode::StaleRevision && !publishCalled,
                    "Pre-publication fence did not reject track alias ambiguity before writing tags");
                require(pub->cleanup(scanner::RatingFilePublication::State::Unchanged),
                    "Could not clean up fenced track-alias publication staging");
                take(await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                    take(writer->settleRatingPublication(writer->aliveToken(), fenceIntent, fenceAttempt,
                        d::RatingIntentState::Stale, true, {}, std::move(reply), false));
                }));
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->finishRatingCleanup(writer->aliveToken(), fenceIntent, fenceAttempt, std::move(reply)));
                }));
            }
            require(digest(fencePathA) == bytesBeforeFence,
                "Fenced track alias ambiguity modified FLAC bytes on disk");
            {
                TagLib::FileRef ref(QFile::encodeName(fencePathA).constData(), false);
                require(!ref.isNull() && ref.file()->properties().value("RATING") == TagLib::StringList("85"),
                    "Fenced track alias ambiguity altered RATING tag");
            }
            require(subDir.entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                "Fenced track alias ambiguity left staging behind");
        }

        // Reconciling a bounce while DISCNUMBER is absent must recover the original position-to-track
        // and position-to-release assignments so restoring DISCNUMBER=1 preserves the track, release,
        // accepted file-of link, and edition-pinned Original playback.
        {
            const auto relPath = std::string("sub/rebound-disc-restore.flac");
            const auto targetPath = subDir.filePath(u"rebound-disc-restore.flac"_s);
            media(subDir, u"rebound-disc-restore.flac"_s);
            retag(targetPath, "Rebound Disc Restore Track", "1", {});
            {
                TagLib::FileRef ref(QFile::encodeName(targetPath).constData(), false);
                require(!ref.isNull(), "Could not open rebound-disc-restore fixture for initial rating");
                auto props = ref.file()->properties();
                props.replace("RATING", TagLib::StringList("85"));
                props.replace("FMPS_RATING", TagLib::StringList("0.85"));
                require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                    "Could not write initial rating on rebound-disc-restore fixture");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto initial = capture(corePath, mediaRoot, relPath);
            require(initial.capture.track.has_value() && !initial.edition.empty(),
                "Rebound-disc-restore fixture lacked initial positioned track and edition");
            const rt::SourceWindow editionWindow{rt::SourceOccurrence{"rebound-disc-restore",
                initial.capture.recording, rt::OccurrenceSource{initial.placement.handle.file, {},
                initial.capture.track}, initial.edition}};
            {
                TagLib::FileRef ref(QFile::encodeName(targetPath).constData(), false);
                require(!ref.isNull(), "Could not open rebound-disc-restore fixture to remove DISCNUMBER");
                auto props = ref.file()->properties();
                props.erase("DISCNUMBER");
                require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                    "Could not remove DISCNUMBER from rebound-disc-restore fixture");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot, true);
                runtime.stop();
            }
            const auto afterStrip = capture(corePath, mediaRoot, relPath);
            require(afterStrip.capture.recording == initial.capture.recording
                && afterStrip.capture.track == initial.capture.track,
                "Removing DISCNUMBER before bounce did not retain original recording and track");
            std::int64_t intentId = 0;
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                    ratingCommand(corePath, targetPath, id("edit"), 87)));
                intentId = outcome.ratingTargets.front().id;
                const auto attemptId = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptId,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot.toStdString());
                require(stage.has_value(), "Could not prepare rebound-disc-restore rating mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare rebound-disc-restore publication");
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish rebound-disc-restore fixture");

                const auto savedPublished = area + u"/saved-rebound-disc.flac"_s;
                const auto strangerPath = area + u"/stranger-rebound-disc.flac"_s;
                QProcess ffmpeg;
                ffmpeg.start(u"ffmpeg"_s, {u"-v"_s, u"error"_s, u"-f"_s, u"lavfi"_s,
                    u"-i"_s, u"sine=frequency=829:sample_rate=48000"_s,
                    u"-t"_s, u"0.35"_s, u"-threads"_s, u"1"_s, u"-c:a"_s, u"flac"_s, strangerPath});
                require(ffmpeg.waitForFinished(10000) && ffmpeg.exitCode() == 0,
                    "Could not create different-media stranger for rebound-disc-restore test");
                {
                    TagLib::FileRef ref(QFile::encodeName(strangerPath).constData(), false);
                    require(!ref.isNull(), "Could not tag stranger for rebound-disc-restore test");
                    TagLib::PropertyMap props;
                    props.insert("TITLE", TagLib::String("Different Piece Stranger"));
                    require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                        "Could not save stranger tags for rebound-disc-restore test");
                }
                require(QFile::rename(targetPath, savedPublished) && QFile::rename(strangerPath, targetPath),
                    "Could not swap stranger into rebound-disc-restore path");
                runScannerCapture(*writer, targetPath, relPath, true);
                const auto duringBounce = readPlainCapture(mediaRoot, relPath);
                require(duringBounce.recording != initial.capture.recording && !duringBounce.track.has_value(),
                    "Different-media bounce did not temporarily detach original capture");
                require(QFile::rename(targetPath, strangerPath) && QFile::rename(savedPublished, targetPath),
                    "Could not restore published inode for rebound-disc-restore test");
                QFile::remove(strangerPath);
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(QTest::qWaitFor([&] {
                    const auto rows = coreSql(profile, generation,
                        "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                        "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                        {std::to_string(intentId)});
                    return rows.size() == 1 && rows[0][0] == std::string("12") && rows[0][1] == std::string("1");
                }, 10000), "Bounce recovery without DISCNUMBER did not settle Published (12, 1)");
                waitRatingIdle(runtime);
                require(subDir.entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                    "Bounce recovery without DISCNUMBER did not retire side directory");
                const auto afterRecovery = capture(corePath, mediaRoot, relPath);
                require(afterRecovery.capture.recording == initial.capture.recording
                    && afterRecovery.capture.track == initial.capture.track
                    && afterRecovery.edition == initial.edition,
                    "Bounce recovery without DISCNUMBER did not restore original recording, track, and edition");
                expect(lookup(runtime.caller, editionWindow, {}, {}).decisions, 0, rt::SourceReason::Original,
                    initial.placement.handle.file);

                // Restoring DISCNUMBER=1 and rescanning must reuse the exact original track and release.
                {
                    TagLib::FileRef ref(QFile::encodeName(targetPath).constData(), false);
                    require(!ref.isNull(), "Could not open rebound-disc-restore fixture to restore DISCNUMBER=1");
                    auto props = ref.file()->properties();
                    props.replace("DISCNUMBER", TagLib::StringList("1"));
                    require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                        "Could not restore DISCNUMBER=1 on rebound-disc-restore fixture");
                }
                runtime.scan(mediaRoot, true);
                const auto afterRestore = capture(corePath, mediaRoot, relPath);
                require(afterRestore.capture.recording == initial.capture.recording
                    && afterRestore.capture.track == initial.capture.track
                    && afterRestore.edition == initial.edition,
                    "Restoring DISCNUMBER=1 after bounce recovery minted a different track or release");
                const auto trackLinks = coreSql(profile, generation,
                    "SELECT k.to_term, k.state FROM link_key k JOIN identity f ON f.rid=k.from_rid "
                    "WHERE f.public_id=?1 AND k.relation='file-of' AND k.to_term LIKE 'track_%' ORDER BY k.to_term",
                    {initial.placement.handle.file});
                require(trackLinks.size() == 1 && trackLinks[0][0] == *initial.capture.track
                    && trackLinks[0][1] == std::string("3"),
                    "Restoring DISCNUMBER=1 after bounce recovery retracted or duplicated the track file-of link");
                expect(lookup(runtime.caller, editionWindow, {}, {}).decisions, 0, rt::SourceReason::Original,
                    initial.placement.handle.file);
                runtime.stop();
            }
        }

        // An independent rejected head beside the scanner's accepted head on an interim replacement
        // recording or track makes that file-of key Conflicted (4); recovery must refuse Published,
        // preserve the conflict state, leave the journal unsettled, and keep side/original intact.
        for (const bool contestTrack : {false, true}) {
            const auto stem = contestTrack ? std::string("contested-interim-track") : std::string("contested-interim-recording");
            const auto relPath = "sub/" + stem + ".flac";
            const auto targetPath = subDir.filePath(QString::fromStdString(stem + ".flac"));
            media(subDir, QString::fromStdString(stem + ".flac"));
            retag(targetPath, contestTrack ? "Contested Interim Track" : "Contested Interim Recording", "1", {});
            {
                TagLib::FileRef ref(QFile::encodeName(targetPath).constData(), false);
                require(!ref.isNull(), "Could not open contested-interim fixture for initial rating");
                auto props = ref.file()->properties();
                props.replace("RATING", TagLib::StringList("85"));
                props.replace("FMPS_RATING", TagLib::StringList("0.85"));
                require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                    "Could not write initial rating on contested-interim fixture");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto original = readPlainCapture(mediaRoot, relPath);
            require(original.track.has_value(), "Expected positioned original capture for contested-interim test");
            std::int64_t intentId = 0;
            std::string attemptId;
            std::string backupPath;
            std::string contestedTarget;
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto install = take(take(d::CoreStore::open(corePath)).installation());
                const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                    ratingCommand(corePath, targetPath, id("edit"), 87)));
                intentId = outcome.ratingTargets.front().id;
                attemptId = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptId,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot.toStdString());
                require(stage.has_value(), "Could not prepare contested-interim rating mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare contested-interim publication");
                backupPath = pub->originalBackupPath();
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish contested-interim fixture");

                const auto savedPublished = area + u"/saved-"_s + QString::fromStdString(stem) + u".flac"_s;
                const auto strangerPath = area + u"/stranger-"_s + QString::fromStdString(stem) + u".flac"_s;
                QProcess ffmpeg;
                ffmpeg.start(u"ffmpeg"_s, {u"-v"_s, u"error"_s, u"-f"_s, u"lavfi"_s,
                    u"-i"_s, contestTrack ? u"sine=frequency=761:sample_rate=48000"_s : u"sine=frequency=733:sample_rate=48000"_s,
                    u"-t"_s, u"0.35"_s, u"-threads"_s, u"1"_s, u"-c:a"_s, u"flac"_s, strangerPath});
                require(ffmpeg.waitForFinished(10000) && ffmpeg.exitCode() == 0,
                    "Could not create different-media stranger for contested-interim test");
                {
                    TagLib::FileRef ref(QFile::encodeName(strangerPath).constData(), false);
                    require(!ref.isNull(), "Could not tag stranger for contested-interim test");
                    TagLib::PropertyMap props;
                    props.insert("TITLE", TagLib::String("Contested Interim Stranger"));
                    props.insert("ALBUM", TagLib::String("Contested Interim Album"));
                    props.insert("DISCNUMBER", TagLib::String("1"));
                    props.insert("TRACKNUMBER", TagLib::String("1"));
                    require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                        "Could not save stranger tags for contested-interim test");
                }
                require(QFile::rename(targetPath, savedPublished) && QFile::rename(strangerPath, targetPath),
                    "Could not swap stranger into contested-interim path");
                runScannerCapture(*writer, targetPath, relPath, true);
                const auto duringBounce = readPlainCapture(mediaRoot, relPath);
                require(duringBounce.recording != original.recording
                    && duringBounce.track.has_value() && *duringBounce.track != *original.track,
                    "Interim stranger capture did not mint distinct recording and track");
                contestedTarget = contestTrack ? *duringBounce.track : duringBounce.recording;
                write(*writer, id("edit"), {link(id("link"), install.writerOrigin,
                    original.file, "file-of", contestedTarget, "rejected")});
                const auto preState = coreSql(profile, generation,
                    "SELECT k.state FROM link_key k JOIN identity f ON f.rid=k.from_rid "
                    "WHERE f.public_id=?1 AND k.relation='file-of' AND k.to_term=?2",
                    {original.file, contestedTarget});
                require(preState.size() == 1 && preState[0][0] == std::string("4"),
                    "Independent rejected head beside scanner accepted head did not produce Conflicted (4)");
                require(QFile::rename(targetPath, strangerPath) && QFile::rename(savedPublished, targetPath),
                    "Could not restore published inode for contested-interim test");
                QFile::remove(strangerPath);
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                waitRatingIdle(runtime);
                const auto rows = coreSql(profile, generation,
                    "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                    "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                    {std::to_string(intentId)});
                require(rows.size() == 1 && rows[0][0] == std::string("0") && rows[0][1] == std::string("0"),
                    "Recovery settled Published despite pre-existing conflicted interim file-of link");
                const auto postState = coreSql(profile, generation,
                    "SELECT k.state FROM link_key k JOIN identity f ON f.rid=k.from_rid "
                    "WHERE f.public_id=?1 AND k.relation='file-of' AND k.to_term=?2",
                    {original.file, contestedTarget});
                require(postState.size() == 1 && postState[0][0] == std::string("4"),
                    "Recovery mutated conflicted interim file-of link away from Conflicted (4)");
                require(QFileInfo::exists(QFile::decodeName(backupPath.c_str())),
                    "Refused conflicted interim recovery deleted side/original");
                runtime.stop();
            }
            if (!backupPath.empty()) unlink(backupPath.c_str());
            for (const auto &side : subDir.entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden))
                QDir(subDir.filePath(side)).removeRecursively();
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                take(await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                    take(writer->settleRatingPublication(writer->aliveToken(), intentId, attemptId,
                        d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), true));
                }));
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->finishRatingCleanup(writer->aliveToken(), intentId, attemptId, std::move(reply)));
                }));
            }
        }

        // Reconciling after a multi-disc history (disc 1 track 1 -> disc 2 track 1 -> stripped DISCNUMBER)
        // must recover every unambiguously witnessed slot for that file and recording without importing
        // replacement stranger slots, keeping edition-pinned playback Original when DISCNUMBER=1 returns.
        {
            const auto relPath = std::string("sub/multidisc-bounce-restore.flac");
            const auto targetPath = subDir.filePath(u"multidisc-bounce-restore.flac"_s);
            media(subDir, u"multidisc-bounce-restore.flac"_s);
            retag(targetPath, "MultiDisc Bounce Track", "1", {});
            {
                TagLib::FileRef ref(QFile::encodeName(targetPath).constData(), false);
                require(!ref.isNull(), "Could not open multidisc-bounce fixture for initial disc 1 rating");
                auto props = ref.file()->properties();
                props.replace("DISCNUMBER", TagLib::StringList("1"));
                props.replace("RATING", TagLib::StringList("85"));
                props.replace("FMPS_RATING", TagLib::StringList("0.85"));
                require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                    "Could not write initial disc 1 tags on multidisc-bounce fixture");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto disc1 = capture(corePath, mediaRoot, relPath);
            require(disc1.capture.track.has_value() && !disc1.edition.empty(),
                "Multi-disc fixture lacked initial disc 1 track and edition");
            const rt::SourceWindow disc1Window{rt::SourceOccurrence{"multidisc-disc1",
                disc1.capture.recording, rt::OccurrenceSource{disc1.placement.handle.file, {},
                disc1.capture.track}, disc1.edition}};
            {
                TagLib::FileRef ref(QFile::encodeName(targetPath).constData(), false);
                require(!ref.isNull(), "Could not open multidisc-bounce fixture for disc 2 retag");
                auto props = ref.file()->properties();
                props.replace("DISCNUMBER", TagLib::StringList("2"));
                require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                    "Could not write disc 2 tag on multidisc-bounce fixture");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot, true);
                runtime.stop();
            }
            const auto disc2 = capture(corePath, mediaRoot, relPath);
            require(disc2.capture.recording == disc1.capture.recording
                && disc2.capture.track.has_value() && *disc2.capture.track != *disc1.capture.track
                && !disc2.edition.empty() && disc2.edition != disc1.edition,
                "Retagging to disc 2 did not preserve recording while assigning a distinct disc 2 slot");
            const rt::SourceWindow disc2Window{rt::SourceOccurrence{"multidisc-disc2",
                disc2.capture.recording, rt::OccurrenceSource{disc2.placement.handle.file, {},
                disc2.capture.track}, disc2.edition}};
            {
                TagLib::FileRef ref(QFile::encodeName(targetPath).constData(), false);
                require(!ref.isNull(), "Could not open multidisc-bounce fixture to strip DISCNUMBER");
                auto props = ref.file()->properties();
                props.erase("DISCNUMBER");
                require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                    "Could not strip DISCNUMBER on multidisc-bounce fixture");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot, true);
                runtime.stop();
            }
            const auto afterStrip = capture(corePath, mediaRoot, relPath);
            require(afterStrip.capture.recording == disc1.capture.recording
                && afterStrip.capture.track == disc2.capture.track,
                "Stripping DISCNUMBER did not retain recording and disc 2 track");
            std::int64_t intentId = 0;
            std::string strangerDisc1Track;
            std::string strangerDisc3Track;
            std::string strangerDisc3Edition;
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                    ratingCommand(corePath, targetPath, id("edit"), 87)));
                intentId = outcome.ratingTargets.front().id;
                const auto attemptId = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptId,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot.toStdString());
                require(stage.has_value(), "Could not prepare multidisc-bounce rating mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare multidisc-bounce publication");
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish multidisc-bounce fixture");

                const auto savedPublished = area + u"/saved-multidisc.flac"_s;
                const auto strangerPath = area + u"/stranger-multidisc.flac"_s;
                QProcess ffmpeg;
                ffmpeg.start(u"ffmpeg"_s, {u"-v"_s, u"error"_s, u"-f"_s, u"lavfi"_s,
                    u"-i"_s, u"sine=frequency=919:sample_rate=48000"_s,
                    u"-t"_s, u"0.35"_s, u"-threads"_s, u"1"_s, u"-c:a"_s, u"flac"_s, strangerPath});
                require(ffmpeg.waitForFinished(10000) && ffmpeg.exitCode() == 0,
                    "Could not create different-media stranger for multidisc-bounce test");
                {
                    TagLib::FileRef ref(QFile::encodeName(strangerPath).constData(), false);
                    require(!ref.isNull(), "Could not tag stranger disc 1 for multidisc-bounce test");
                    TagLib::PropertyMap props;
                    props.insert("TITLE", TagLib::String("MultiDisc Stranger"));
                    props.insert("ALBUM", TagLib::String("MultiDisc Stranger Album"));
                    props.insert("DISCNUMBER", TagLib::String("1"));
                    props.insert("TRACKNUMBER", TagLib::String("1"));
                    require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                        "Could not save stranger disc 1 tags for multidisc-bounce test");
                }
                require(QFile::rename(targetPath, savedPublished) && QFile::rename(strangerPath, targetPath),
                    "Could not swap stranger into multidisc-bounce path");
                runScannerCapture(*writer, targetPath, relPath, true);
                const auto strangerD1 = readPlainCapture(mediaRoot, relPath);
                require(strangerD1.recording != disc1.capture.recording && strangerD1.track.has_value()
                    && *strangerD1.track != *disc1.capture.track,
                    "Stranger disc 1 capture did not detach from original recording and track");
                strangerDisc1Track = *strangerD1.track;
                {
                    TagLib::FileRef ref(QFile::encodeName(targetPath).constData(), false);
                    require(!ref.isNull(), "Could not retag stranger to disc 3 for multidisc-bounce test");
                    auto props = ref.file()->properties();
                    props.replace("DISCNUMBER", TagLib::StringList("3"));
                    require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                        "Could not save stranger disc 3 tag for multidisc-bounce test");
                }
                runScannerCapture(*writer, targetPath, relPath, true);
                const auto strangerD3 = capture(corePath, mediaRoot, relPath);
                require(strangerD3.capture.recording == strangerD1.recording && strangerD3.capture.track.has_value(),
                    "Stranger disc 3 capture did not create a distinct replacement slot");
                strangerDisc3Track = *strangerD3.capture.track;
                strangerDisc3Edition = strangerD3.edition;
                require(QFile::rename(targetPath, strangerPath) && QFile::rename(savedPublished, targetPath),
                    "Could not restore published inode for multidisc-bounce test");
                QFile::remove(strangerPath);
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(QTest::qWaitFor([&] {
                    const auto rows = coreSql(profile, generation,
                        "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                        "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                        {std::to_string(intentId)});
                    return rows.size() == 1 && rows[0][0] == std::string("12") && rows[0][1] == std::string("1");
                }, 10000), "Multi-disc bounce recovery did not settle Published (12, 1)");
                waitRatingIdle(runtime);
                require(subDir.entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                    "Multi-disc bounce recovery did not retire side directory");
                const auto afterRecovery = capture(corePath, mediaRoot, relPath);
                require(afterRecovery.capture.recording == disc1.capture.recording
                    && afterRecovery.capture.track == disc2.capture.track
                    && afterRecovery.edition == disc2.edition,
                    "Multi-disc bounce recovery did not restore disc 2 track and edition");
                expect(lookup(runtime.caller, disc2Window, {}, {}).decisions, 0, rt::SourceReason::Original,
                    disc1.placement.handle.file);

                // Restoring DISCNUMBER=1 must reuse the original disc 1 track and release, not mint new IDs or use stranger's slot.
                {
                    TagLib::FileRef ref(QFile::encodeName(targetPath).constData(), false);
                    require(!ref.isNull(), "Could not open multidisc-bounce fixture to restore DISCNUMBER=1");
                    auto props = ref.file()->properties();
                    props.replace("DISCNUMBER", TagLib::StringList("1"));
                    require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                        "Could not restore DISCNUMBER=1 on multidisc-bounce fixture");
                }
                runtime.scan(mediaRoot, true);
                const auto afterDisc1 = capture(corePath, mediaRoot, relPath);
                require(afterDisc1.capture.recording == disc1.capture.recording
                    && afterDisc1.capture.track == disc1.capture.track
                    && afterDisc1.edition == disc1.edition
                    && *afterDisc1.capture.track != strangerDisc1Track,
                    "Restoring DISCNUMBER=1 after multi-disc bounce recovery lost original disc 1 track or release");
                expect(lookup(runtime.caller, disc1Window, {}, {}).decisions, 0, rt::SourceReason::Original,
                    disc1.placement.handle.file);

                // Switching back to DISCNUMBER=2 must still reuse the original disc 2 track and release.
                {
                    TagLib::FileRef ref(QFile::encodeName(targetPath).constData(), false);
                    require(!ref.isNull(), "Could not open multidisc-bounce fixture to restore DISCNUMBER=2");
                    auto props = ref.file()->properties();
                    props.replace("DISCNUMBER", TagLib::StringList("2"));
                    require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                        "Could not restore DISCNUMBER=2 on multidisc-bounce fixture");
                }
                runtime.scan(mediaRoot, true);
                const auto afterDisc2 = capture(corePath, mediaRoot, relPath);
                require(afterDisc2.capture.recording == disc1.capture.recording
                    && afterDisc2.capture.track == disc2.capture.track
                    && afterDisc2.edition == disc2.edition,
                    "Restoring DISCNUMBER=2 after multi-disc bounce recovery lost original disc 2 track or release");
                expect(lookup(runtime.caller, disc2Window, {}, {}).decisions, 0, rt::SourceReason::Original,
                    disc1.placement.handle.file);

                // Setting DISCNUMBER=3 must never reuse the stranger replacement's disc 3 slot.
                {
                    TagLib::FileRef ref(QFile::encodeName(targetPath).constData(), false);
                    require(!ref.isNull(), "Could not open multidisc-bounce fixture to test DISCNUMBER=3");
                    auto props = ref.file()->properties();
                    props.replace("DISCNUMBER", TagLib::StringList("3"));
                    require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                        "Could not set DISCNUMBER=3 on multidisc-bounce fixture");
                }
                runtime.scan(mediaRoot, true);
                const auto afterDisc3 = capture(corePath, mediaRoot, relPath);
                require(afterDisc3.capture.recording == disc1.capture.recording
                    && afterDisc3.capture.track.has_value()
                    && *afterDisc3.capture.track != strangerDisc3Track
                    && afterDisc3.edition != strangerDisc3Edition,
                    "Reconciliation imported a replacement stranger's disc 3 slot into the authorized file");
                runtime.stop();
            }
        }

        // Pending Matching no-op settlement must enforce live binding eligibility, refusing
        // Matching (11, 1) when an unrelated accepted or conflicted file-of target exists, while
        // preserving Cancelled/Superseded no-op terminal states and not starving later journals.
        {
            const auto otherRel = std::string("sub/matching-other.flac");
            const auto otherPath = subDir.filePath(u"matching-other.flac"_s);
            const auto acceptedRel = std::string("sub/matching-compete-accepted.flac");
            const auto acceptedPath = subDir.filePath(u"matching-compete-accepted.flac"_s);
            const auto conflictedRel = std::string("sub/matching-compete-conflicted.flac");
            const auto conflictedPath = subDir.filePath(u"matching-compete-conflicted.flac"_s);
            const auto cancelRel = std::string("sub/matching-cancel-compete.flac");
            const auto cancelPath = subDir.filePath(u"matching-cancel-compete.flac"_s);
            const auto supersedeRel = std::string("sub/matching-supersede-compete.flac");
            const auto supersedePath = subDir.filePath(u"matching-supersede-compete.flac"_s);
            const auto healthyRel = std::string("sub/matching-healthy-peer.flac");
            const auto healthyPath = subDir.filePath(u"matching-healthy-peer.flac"_s);
            const auto makeRated = [&](const QString &name, const char *title, const char *trackNo) {
                const auto filePath = subDir.filePath(name);
                media(subDir, name);
                retag(filePath, title, trackNo, {});
                TagLib::FileRef ref(QFile::encodeName(filePath).constData(), false);
                require(!ref.isNull(), "Could not open matching-eligibility fixture");
                auto props = ref.file()->properties();
                props.replace("RATING", TagLib::StringList("85"));
                props.replace("FMPS_RATING", TagLib::StringList("0.85"));
                require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                    "Could not write initial 85 rating on matching-eligibility fixture");
                return filePath;
            };
            makeRated(u"matching-other.flac"_s, "Matching Other", "1");
            makeRated(u"matching-compete-accepted.flac"_s, "Matching Compete Accepted", "2");
            makeRated(u"matching-compete-conflicted.flac"_s, "Matching Compete Conflicted", "3");
            makeRated(u"matching-cancel-compete.flac"_s, "Matching Cancel Compete", "4");
            makeRated(u"matching-supersede-compete.flac"_s, "Matching Supersede Compete", "5");
            makeRated(u"matching-healthy-peer.flac"_s, "Matching Healthy Peer", "6");
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto otherCap = readPlainCapture(mediaRoot, otherRel);
            const auto acceptedCap = readPlainCapture(mediaRoot, acceptedRel);
            const auto conflictedCap = readPlainCapture(mediaRoot, conflictedRel);
            const auto cancelCap = readPlainCapture(mediaRoot, cancelRel);
            const auto supersedeCap = readPlainCapture(mediaRoot, supersedeRel);
            const auto acceptedDigest = digest(acceptedPath);
            const auto conflictedDigest = digest(conflictedPath);
            std::int64_t acceptedIntent = 0, conflictedIntent = 0, cancelIntent = 0, supersedeIntent = 0, healthyIntent = 0;
            std::string acceptedAttempt, conflictedAttempt;
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto install = take(take(d::CoreStore::open(corePath)).installation());
                const auto stageMatching = [&](const QString &targetPath, std::string &attemptOut) {
                    const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                        ratingCommand(corePath, targetPath, id("edit"), 85)));
                    const auto intentId = outcome.ratingTargets.front().id;
                    attemptOut = id("edit");
                    take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptOut,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                    auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptOut, stageRoot.toStdString());
                    require(stage.has_value(), "Could not prepare matching no-op mirror");
                    auto pub = scanner::RatingFilePublication::prepare(*stage);
                    require(pub.has_value() && pub->originalBackupPath().empty(),
                        "Expected no-op already-matching publication manifest");
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                    }));
                    return intentId;
                };
                acceptedIntent = stageMatching(acceptedPath, acceptedAttempt);
                conflictedIntent = stageMatching(conflictedPath, conflictedAttempt);
                std::string cancelAttempt, supersedeAttempt, healthyAttempt;
                cancelIntent = stageMatching(cancelPath, cancelAttempt);
                supersedeIntent = stageMatching(supersedePath, supersedeAttempt);
                healthyIntent = stageMatching(healthyPath, healthyAttempt);

                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{id("edit"),
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Cancel, cancelIntent, cancelAttempt}, {}}));
                take(submit<d::CoreCommandOutcome>(*writer, ratingCommand(corePath, supersedePath, id("edit"), 60)));

                write(*writer, id("edit"), {
                    link(id("link"), install.writerOrigin, acceptedCap.file, "file-of", otherCap.recording, "accepted"),
                    link(id("link"), install.writerOrigin, conflictedCap.file, "file-of", otherCap.recording, "accepted"),
                    link(id("link"), install.writerOrigin, conflictedCap.file, "file-of", otherCap.recording, "rejected"),
                    link(id("link"), install.writerOrigin, cancelCap.file, "file-of", otherCap.recording, "accepted"),
                    link(id("link"), install.writerOrigin, supersedeCap.file, "file-of", otherCap.recording, "accepted"),
                });
                const auto conflictPre = coreSql(profile, generation,
                    "SELECT k.state FROM link_key k JOIN identity f ON f.rid=k.from_rid "
                    "WHERE f.public_id=?1 AND k.relation='file-of' AND k.to_term=?2",
                    {conflictedCap.file, otherCap.recording});
                require(conflictPre.size() == 1 && conflictPre[0][0] == std::string("4"),
                    "Expected Conflicted (4) competing file-of key for Matching test");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(QTest::qWaitFor([&] {
                    const auto rows = coreSql(profile, generation,
                        "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                        "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                        {std::to_string(healthyIntent)});
                    return rows.size() == 1 && rows[0][0] == std::string("11") && rows[0][1] == std::string("1");
                }, 10000), "Deferred Matching journals starved healthy Matching peer journal");
                waitRatingIdle(runtime);
                const auto queryIntent = [&](std::int64_t idValue) {
                    return coreSql(profile, generation,
                        "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                        "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                        {std::to_string(idValue)});
                };
                const auto acceptedRow = queryIntent(acceptedIntent);
                require(acceptedRow.size() == 1 && acceptedRow[0][0] == std::string("0")
                    && acceptedRow[0][1] == std::string("0"),
                    "Pending Matching no-op settled despite competing accepted file-of target");
                const auto conflictedRow = queryIntent(conflictedIntent);
                require(conflictedRow.size() == 1 && conflictedRow[0][0] == std::string("0")
                    && conflictedRow[0][1] == std::string("0"),
                    "Pending Matching no-op settled despite competing conflicted file-of target");
                const auto conflictPost = coreSql(profile, generation,
                    "SELECT k.state FROM link_key k JOIN identity f ON f.rid=k.from_rid "
                    "WHERE f.public_id=?1 AND k.relation='file-of' AND k.to_term=?2",
                    {conflictedCap.file, otherCap.recording});
                require(conflictPost.size() == 1 && conflictPost[0][0] == std::string("4"),
                    "Refused Matching settlement altered conflicted file-of key state");
                const auto cancelRow = queryIntent(cancelIntent);
                require(cancelRow.size() == 1 && cancelRow[0][0] == std::string("9") && !cancelRow[0][1].has_value(),
                    "Cancelled no-op intent did not preserve Cancelled state and clear unsettled journal");
                const auto supersedeRow = queryIntent(supersedeIntent);
                require(supersedeRow.size() == 1 && supersedeRow[0][0] == std::string("8") && !supersedeRow[0][1].has_value(),
                    "Superseded no-op intent did not preserve Superseded state and clear unsettled journal");
                require(digest(acceptedPath) == acceptedDigest && digest(conflictedPath) == conflictedDigest,
                    "Refused Matching settlement modified FLAC bytes on disk");
                runtime.stop();
            }
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                for (const auto &[intentId, attemptId] : {
                         std::pair{acceptedIntent, acceptedAttempt},
                         std::pair{conflictedIntent, conflictedAttempt}}) {
                    take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{id("edit"),
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Cancel, intentId, attemptId}, {}}));
                    take(await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), intentId, attemptId,
                            d::RatingIntentState::Matching, true, {}, std::move(reply), false));
                    }));
                }
            }
        }

        // An independent retracted head beside the scanner's accepted head on an interim replacement
        // recording or track projects Conflicted (4). Both direct recovery and an ordinary scanner
        // capture of the restored output before recovery must preserve the conflict and both heads,
        // keep the journal unsettled, and leave side/original intact.
        for (const bool contestTrack : {false, true}) {
            for (const bool rescanBeforeRecovery : {false, true}) {
                const auto stem = std::string(contestTrack ? "contested-retracted-track-" : "contested-retracted-rec-")
                    + (rescanBeforeRecovery ? "rescan" : "direct");
                const auto relPath = "sub/" + stem + ".flac";
                const auto targetPath = subDir.filePath(QString::fromStdString(stem + ".flac"));
                media(subDir, QString::fromStdString(stem + ".flac"));
                const auto title = std::string(contestTrack ? "Contested Retracted Track " : "Contested Retracted Recording ")
                    + (rescanBeforeRecovery ? "rescan" : "direct");
                retag(targetPath, title.c_str(), "1", {});
                {
                    TagLib::FileRef ref(QFile::encodeName(targetPath).constData(), false);
                    require(!ref.isNull(), "Could not open contested-retracted fixture for initial rating");
                    auto props = ref.file()->properties();
                    props.replace("RATING", TagLib::StringList("85"));
                    props.replace("FMPS_RATING", TagLib::StringList("0.85"));
                    require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                        "Could not write initial rating on contested-retracted fixture");
                }
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.scan(mediaRoot);
                    runtime.stop();
                }
                const auto original = readPlainCapture(mediaRoot, relPath);
                require(original.track.has_value(), "Expected positioned original capture for contested-retracted test");
                std::int64_t intentId = 0;
                std::string attemptId;
                std::string backupPath;
                QByteArray backupDigest;
                std::string contestedTarget;
                std::vector<std::string> expectedHeads;
                {
                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    const auto install = take(take(d::CoreStore::open(corePath)).installation());
                    const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                        ratingCommand(corePath, targetPath, id("edit"), 87)));
                    intentId = outcome.ratingTargets.front().id;
                    attemptId = id("edit");
                    take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptId,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                    auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot.toStdString());
                    require(stage.has_value(), "Could not prepare contested-retracted rating mirror");
                    auto pub = scanner::RatingFilePublication::prepare(*stage);
                    require(pub.has_value(), "Could not prepare contested-retracted publication");
                    backupPath = pub->originalBackupPath();
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                    }));
                    require(pub->publish() == scanner::RatingFilePublication::State::Published,
                        "Could not publish contested-retracted fixture");
                    backupDigest = digest(QFile::decodeName(backupPath.c_str()));

                    const auto savedPublished = area + u"/saved-"_s + QString::fromStdString(stem) + u".flac"_s;
                    const auto strangerPath = area + u"/stranger-"_s + QString::fromStdString(stem) + u".flac"_s;
                    QProcess ffmpeg;
                    const auto freq = contestTrack
                        ? (rescanBeforeRecovery ? u"sine=frequency=821:sample_rate=48000"_s : u"sine=frequency=811:sample_rate=48000"_s)
                        : (rescanBeforeRecovery ? u"sine=frequency=797:sample_rate=48000"_s : u"sine=frequency=787:sample_rate=48000"_s);
                    ffmpeg.start(u"ffmpeg"_s, {u"-v"_s, u"error"_s, u"-f"_s, u"lavfi"_s,
                        u"-i"_s, freq, u"-t"_s, u"0.35"_s, u"-threads"_s, u"1"_s, u"-c:a"_s, u"flac"_s, strangerPath});
                    require(ffmpeg.waitForFinished(10000) && ffmpeg.exitCode() == 0,
                        "Could not create stranger for contested-retracted test");
                    {
                        TagLib::FileRef ref(QFile::encodeName(strangerPath).constData(), false);
                        require(!ref.isNull(), "Could not tag stranger for contested-retracted test");
                        TagLib::PropertyMap props;
                        props.insert("TITLE", TagLib::String("Contested Retracted Stranger"));
                        props.insert("ALBUM", TagLib::String("Contested Retracted Album"));
                        props.insert("DISCNUMBER", TagLib::String("1"));
                        props.insert("TRACKNUMBER", TagLib::String("1"));
                        require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                            "Could not save stranger tags for contested-retracted test");
                    }
                    require(QFile::rename(targetPath, savedPublished) && QFile::rename(strangerPath, targetPath),
                        "Could not swap stranger into contested-retracted path");
                    runScannerCapture(*writer, targetPath, relPath, true);
                    const auto duringBounce = readPlainCapture(mediaRoot, relPath);
                    require(duringBounce.recording != original.recording
                        && duringBounce.track.has_value() && *duringBounce.track != *original.track,
                        "Interim stranger capture did not mint distinct recording and track");
                    contestedTarget = contestTrack ? *duringBounce.track : duringBounce.recording;
                    write(*writer, id("edit"), {link(id("link"), install.writerOrigin,
                        original.file, "file-of", contestedTarget, "retracted")});
                    const auto preHeads = take(take(d::CoreStore::open(corePath)).linkHeads(
                        {original.file, "file-of", d::EntityTarget{contestedTarget}}));
                    require(preHeads.state == d::LinkState::Conflicted && preHeads.heads.ids.size() == 2,
                        "Independent retracted head beside scanner accepted head did not produce Conflicted (4)");
                    expectedHeads = preHeads.heads.ids;
                    require(QFile::rename(targetPath, strangerPath) && QFile::rename(savedPublished, targetPath),
                        "Could not restore published inode for contested-retracted test");
                    QFile::remove(strangerPath);
                    if (rescanBeforeRecovery) {
                        runScannerCapture(*writer, targetPath, relPath, true);
                        const auto afterRescan = take(take(d::CoreStore::open(corePath)).linkHeads(
                            {original.file, "file-of", d::EntityTarget{contestedTarget}}));
                        require(afterRescan.state == d::LinkState::Conflicted && afterRescan.heads.ids == expectedHeads,
                            "Ordinary scanner capture cleared a Conflicted file-of key formed with an independent retracted head");
                    }
                }
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    waitRatingIdle(runtime);
                    const auto rows = coreSql(profile, generation,
                        "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                        "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                        {std::to_string(intentId)});
                    require(rows.size() == 1 && rows[0][0] == std::string("0") && rows[0][1] == std::string("0"),
                        "Recovery settled Published despite Conflicted file-of key with independent retracted head");
                    const auto postHeads = take(take(d::CoreStore::open(corePath)).linkHeads(
                        {original.file, "file-of", d::EntityTarget{contestedTarget}}));
                    require(postHeads.state == d::LinkState::Conflicted && postHeads.heads.ids == expectedHeads,
                        "Recovery mutated Conflicted file-of key heads away from Conflicted (4)");
                    require(QFileInfo::exists(QFile::decodeName(backupPath.c_str()))
                        && digest(QFile::decodeName(backupPath.c_str())) == backupDigest,
                        "Refused contested-retracted recovery removed or modified side/original");
                    runtime.stop();
                }
                if (!backupPath.empty()) unlink(backupPath.c_str());
                for (const auto &side : subDir.entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden))
                    QDir(subDir.filePath(side)).removeRecursively();
                {
                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    take(await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), intentId, attemptId,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), true));
                    }));
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer->finishRatingCleanup(writer->aliveToken(), intentId, attemptId, std::move(reply)));
                    }));
                }
            }
        }

        // Restarting the rating worker while an unavailable scan root is physically absent must defer
        // non-terminal Matching and Published journals without settling ExternalConflict, preserve
        // terminal Cancelled/Superseded no-op cleanup, keep other available roots unstarved, and
        // automatically settle both deferred journals when the exact directory returns and scans available.
        {
            const auto offlineRoot = area + u"/offline-unavail-root"_s;
            const auto awayOfflineRoot = area + u"/offline-unavail-root-away"_s;
            const auto peerRoot = area + u"/offline-unavail-peer"_s;
            require(QDir().mkpath(offlineRoot) && QDir().mkpath(peerRoot),
                "Missing offline-unavailable fixture directories");
            const auto makeOfflineRated = [&](const QString &dir, const QString &name, const char *title, const char *trackNo) {
                const auto filePath = media(QDir(dir), name);
                retag(filePath, title, trackNo, {});
                TagLib::FileRef ref(QFile::encodeName(filePath).constData(), false);
                require(!ref.isNull(), "Could not open offline-unavailable fixture for initial rating");
                auto props = ref.file()->properties();
                props.replace("RATING", TagLib::StringList("85"));
                props.replace("FMPS_RATING", TagLib::StringList("0.85"));
                require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                    "Could not write initial 85 rating on offline-unavailable fixture");
                return filePath;
            };
            const auto matchingFile = makeOfflineRated(offlineRoot, u"matching-noop.flac"_s, "Offline Matching", "1");
            const auto publishedFile = makeOfflineRated(offlineRoot, u"published-write.flac"_s, "Offline Published", "2");
            const auto cancelFile = makeOfflineRated(offlineRoot, u"cancelled-noop.flac"_s, "Offline Cancelled", "3");
            const auto supersedeFile = makeOfflineRated(offlineRoot, u"superseded-noop.flac"_s, "Offline Superseded", "4");
            const auto peerFile = makeOfflineRated(peerRoot, u"peer.flac"_s, "Available Peer", "5");
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(offlineRoot);
                runtime.scan(peerRoot);
                runtime.stop();
            }
            const auto matchingDigestBefore = digest(matchingFile);
            std::int64_t matchingIntent = 0, publishedIntent = 0, cancelIntent = 0, supersedeIntent = 0;
            std::string publishedSideRel;
            QByteArray backupDigest;
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto stageMatching = [&](const QString &filePath, std::string &attemptOut) {
                    const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                        ratingCommand(corePath, filePath, id("edit"), 85)));
                    const auto intentId = outcome.ratingTargets.front().id;
                    attemptOut = id("edit");
                    take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptOut,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                    auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptOut, stageRoot.toStdString());
                    require(stage.has_value(), "Could not prepare offline no-op mirror");
                    auto pub = scanner::RatingFilePublication::prepare(*stage);
                    require(pub.has_value() && pub->originalBackupPath().empty(),
                        "Expected no-op publication manifest for offline Matching test");
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                    }));
                    return intentId;
                };
                std::string matchingAttempt, cancelAttempt, supersedeAttempt;
                matchingIntent = stageMatching(matchingFile, matchingAttempt);
                cancelIntent = stageMatching(cancelFile, cancelAttempt);
                supersedeIntent = stageMatching(supersedeFile, supersedeAttempt);

                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{id("edit"),
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Cancel, cancelIntent, cancelAttempt}, {}}));
                take(submit<d::CoreCommandOutcome>(*writer, ratingCommand(corePath, supersedeFile, id("edit"), 60)));

                const auto pubOutcome = take(submit<d::CoreCommandOutcome>(*writer,
                    ratingCommand(corePath, publishedFile, id("edit"), 87)));
                publishedIntent = pubOutcome.ratingTargets.front().id;
                const auto pubAttempt = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{pubAttempt,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, publishedIntent, {}}, {}}));
                auto stage = scanner::prepareCoreRatingMirror(corePath, publishedIntent, pubAttempt, stageRoot.toStdString());
                require(stage.has_value(), "Could not prepare offline Published mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare offline Published publication");
                const auto backupPath = pub->originalBackupPath();
                publishedSideRel = QDir(offlineRoot).relativeFilePath(QFile::decodeName(backupPath.c_str())).toStdString();
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish offline Published fixture");
                backupDigest = digest(QFile::decodeName(backupPath.c_str()));

                // Move the entire scan root away and mark it unavailable before restarting the worker.
                require(QDir().rename(offlineRoot, awayOfflineRoot), "Could not move offline scan root away");
                const auto scan = take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{id("edit"),
                    d::BeginFileScan{offlineRoot.toStdString()}, {}}));
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{id("edit"),
                    d::FinishFileScan{*scan.fileScan, false, ScanRootAvailability::Unavailable, {}}, {}}));
            }
            const auto awayBackupPath = QDir(awayOfflineRoot).filePath(QString::fromStdString(publishedSideRel));
            require(QFileInfo::exists(awayBackupPath) && digest(awayBackupPath) == backupDigest,
                "Expected side/original to remain intact inside moved-away offline root");
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                waitRatingIdle(runtime);
                const auto [peerEdit, peerState] = rateThroughRuntime(runtime, corePath, peerFile, 92);
                require(peerState == d::RatingIntentState::Published,
                    "Offline unavailable root starved rating on an independent available peer root");
                const auto peerRow = coreSql(profile, generation,
                    "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                    "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.edit=?1", {peerEdit});
                require(peerRow.size() == 1 && peerRow[0][0] == std::string("12") && peerRow[0][1] == std::string("1"),
                    "Available peer root rating did not settle Published (12, 1)");
                {
                    TagLib::FileRef ref(QFile::encodeName(peerFile).constData(), false);
                    require(!ref.isNull() && ref.file()->properties().value("RATING") == TagLib::StringList("92"),
                        "Available peer root did not write RATING=92 while other root was offline");
                }
                const auto queryIntent = [&](std::int64_t idValue) {
                    return coreSql(profile, generation,
                        "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                        "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                        {std::to_string(idValue)});
                };
                const auto matchRow = queryIntent(matchingIntent);
                require(matchRow.size() == 1 && matchRow[0][0] == std::string("0") && matchRow[0][1] == std::string("0"),
                    "Offline unavailable root settled pending Matching no-op as ExternalConflict instead of deferring");
                const auto pubRow = queryIntent(publishedIntent);
                require(pubRow.size() == 1 && pubRow[0][0] == std::string("0") && pubRow[0][1] == std::string("0"),
                    "Offline unavailable root settled Published write as ExternalConflict instead of deferring");
                const auto cancelRow = queryIntent(cancelIntent);
                require(cancelRow.size() == 1 && cancelRow[0][0] == std::string("9") && !cancelRow[0][1].has_value(),
                    "Offline unavailable root failed to preserve Cancelled no-op and clean up its journal");
                const auto supersedeRow = queryIntent(supersedeIntent);
                require(supersedeRow.size() == 1 && supersedeRow[0][0] == std::string("8") && !supersedeRow[0][1].has_value(),
                    "Offline unavailable root failed to preserve Superseded no-op and clean up its journal");
                require(QFileInfo::exists(awayBackupPath) && digest(awayBackupPath) == backupDigest,
                    "Offline unavailable deferral altered side/original");
                require(std::ranges::none_of(runtime.notices, [](const QString &msg) {
                    return msg.contains(QChar(0x2014));
                }), "Offline unavailable deferral notice contained an em-dash");

                // Return the exact same directory and run an available scan: both journals must settle cleanly.
                require(QDir().rename(awayOfflineRoot, offlineRoot), "Could not return offline scan root directory");
                runtime.scan(offlineRoot);
                require(QTest::qWaitFor([&] {
                    const auto matchStatus = queryIntent(matchingIntent);
                    const auto pubStatus = queryIntent(publishedIntent);
                    return matchStatus.size() == 1 && matchStatus[0][0] == std::string("11") && matchStatus[0][1] == std::string("1")
                        && pubStatus.size() == 1 && pubStatus[0][0] == std::string("12") && pubStatus[0][1] == std::string("1");
                }, 10000), "Returning offline root and running available scan did not settle Matching and Published");
                waitRatingIdle(runtime);
                require(QDir(offlineRoot).entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                    "Settled Published journal after offline root return did not retire side/original");
                require(digest(matchingFile) == matchingDigestBefore,
                    "Recovered Matching no-op modified FLAC bytes on disk");
                {
                    TagLib::FileRef refM(QFile::encodeName(matchingFile).constData(), false);
                    TagLib::FileRef refP(QFile::encodeName(publishedFile).constData(), false);
                    require(!refM.isNull() && refM.file()->properties().value("RATING") == TagLib::StringList("85")
                        && !refP.isNull() && refP.file()->properties().value("RATING") == TagLib::StringList("87"),
                        "Recovered offline root files did not preserve expected RATING tags");
                }
                require(coreSql(profile, generation,
                    "SELECT count(*) FROM ops_file_root_unavailable u JOIN ops_file_root r ON r.root=u.root "
                    "WHERE r.absolute_path=?1", {offlineRoot.toStdString()})[0][0] == std::string("0"),
                    "Available scan did not clear ops_file_root_unavailable for returned offline root");
                runtime.stop();
            }
        }

        // Losing a library root while the process is stopped, before any scan records
        // ops_file_root_unavailable, must defer intact Matching and Published journals instead of
        // settling ExternalConflict, keep peer roots unstarved and terminal no-ops cleanable,
        // preserve genuine ExternalConflict on an accessible root, and automatically settle on
        // the next available scan of the restored root even with zero unavailable rows.
        {
            const auto silentOfflineRoot = area + u"/silent-offline-root"_s;
            const auto silentOfflineAway = area + u"/silent-offline-root-away"_s;
            const auto silentPeerRoot = area + u"/silent-offline-peer"_s;
            const auto accessibleRoot = area + u"/accessible-conflict-control"_s;
            require(QDir().mkpath(silentOfflineRoot) && QDir().mkpath(silentPeerRoot) && QDir().mkpath(accessibleRoot),
                "Missing silent-offline fixture directories");
            const auto makeRated = [&](const QString &dir, const QString &name, const char *title, const char *trackNo) {
                const auto filePath = media(QDir(dir), name);
                retag(filePath, title, trackNo, {});
                TagLib::FileRef ref(QFile::encodeName(filePath).constData(), false);
                require(!ref.isNull(), "Could not open silent-offline fixture for initial rating");
                auto props = ref.file()->properties();
                props.replace("RATING", TagLib::StringList("85"));
                props.replace("FMPS_RATING", TagLib::StringList("0.85"));
                require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                    "Could not write initial 85 rating on silent-offline fixture");
                return filePath;
            };
            const auto offMatch = makeRated(silentOfflineRoot, u"match.flac"_s, "Silent Offline Match", "1");
            const auto offPub = makeRated(silentOfflineRoot, u"pub.flac"_s, "Silent Offline Pub", "2");
            const auto offCancel = makeRated(silentOfflineRoot, u"cancel.flac"_s, "Silent Offline Cancel", "3");
            const auto offSupersede = makeRated(silentOfflineRoot, u"supersede.flac"_s, "Silent Offline Supersede", "4");
            const auto peerTrack = makeRated(silentPeerRoot, u"peer.flac"_s, "Silent Offline Peer", "5");
            const auto ctlMissingMatch = makeRated(accessibleRoot, u"missing-match.flac"_s, "Missing Match Control", "6");
            const auto ctlMissingPub = makeRated(accessibleRoot, u"missing-pub.flac"_s, "Missing Pub Control", "7");
            const auto ctlReplacedPub = makeRated(accessibleRoot, u"replaced-pub.flac"_s, "Replaced Pub Control", "8");
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(silentOfflineRoot);
                runtime.scan(silentPeerRoot);
                runtime.scan(accessibleRoot);
                runtime.stop();
            }
            const auto offMatchDigest = digest(offMatch);
            std::int64_t offMatchIntent = 0, offPubIntent = 0, offCancelIntent = 0, offSupersedeIntent = 0;
            std::int64_t ctlMissingMatchIntent = 0, ctlMissingPubIntent = 0, ctlReplacedPubIntent = 0;
            std::string offMatchAttempt, offPubAttempt;
            std::string offPubSideRel, ctlMissingBackup, ctlReplacedBackup;
            QByteArray offPubDigest, offPubBackupDigest;
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto stageNoOp = [&](const QString &filePath, std::string &attemptOut) {
                    const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                        ratingCommand(corePath, filePath, id("edit"), 85)));
                    const auto intentId = outcome.ratingTargets.front().id;
                    attemptOut = id("edit");
                    take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptOut,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                    auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptOut, stageRoot.toStdString());
                    require(stage.has_value(), "Could not prepare silent-offline no-op mirror");
                    auto pub = scanner::RatingFilePublication::prepare(*stage);
                    require(pub.has_value() && !pub->hasStage(), "Expected no-op manifest for silent-offline test");
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                    }));
                    return intentId;
                };
                const auto stagePublished = [&](const QString &filePath, std::string &attemptOut, std::string &backupOut) {
                    const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                        ratingCommand(corePath, filePath, id("edit"), 87)));
                    const auto intentId = outcome.ratingTargets.front().id;
                    attemptOut = id("edit");
                    take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptOut,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                    auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptOut, stageRoot.toStdString());
                    require(stage.has_value(), "Could not prepare silent-offline published mirror");
                    auto pub = scanner::RatingFilePublication::prepare(*stage);
                    require(pub.has_value() && pub->hasStage(), "Expected staged manifest for silent-offline test");
                    backupOut = pub->originalBackupPath();
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                    }));
                    require(pub->publish() == scanner::RatingFilePublication::State::Published,
                        "Could not publish silent-offline fixture");
                    return intentId;
                };
                std::string cancelAttempt, supersedeAttempt, ctlMissMatchAttempt, ctlMissPubAttempt, ctlRepPubAttempt;
                offMatchIntent = stageNoOp(offMatch, offMatchAttempt);
                offCancelIntent = stageNoOp(offCancel, cancelAttempt);
                offSupersedeIntent = stageNoOp(offSupersede, supersedeAttempt);
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{id("edit"),
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Cancel, offCancelIntent, cancelAttempt}, {}}));
                take(submit<d::CoreCommandOutcome>(*writer, ratingCommand(corePath, offSupersede, id("edit"), 60)));

                std::string offPubBackup;
                offPubIntent = stagePublished(offPub, offPubAttempt, offPubBackup);
                offPubSideRel = QDir(silentOfflineRoot).relativeFilePath(QFile::decodeName(offPubBackup.c_str())).toStdString();
                offPubDigest = digest(offPub);
                offPubBackupDigest = digest(QFile::decodeName(offPubBackup.c_str()));

                ctlMissingMatchIntent = stageNoOp(ctlMissingMatch, ctlMissMatchAttempt);
                ctlMissingPubIntent = stagePublished(ctlMissingPub, ctlMissPubAttempt, ctlMissingBackup);
                ctlReplacedPubIntent = stagePublished(ctlReplacedPub, ctlRepPubAttempt, ctlReplacedBackup);

                // Move the entire library root away WITHOUT recording any ops_file_root_unavailable row.
                require(QDir().rename(silentOfflineRoot, silentOfflineAway),
                    "Could not rename silent-offline library root away");
                require(coreSql(profile, generation, "SELECT count(*) FROM ops_file_root_unavailable")[0][0] == std::string("0"),
                    "Expected zero ops_file_root_unavailable rows for silent-offline test");

                // Direct owner settlements against the unreachable root must fail with StaleRevision.
                const auto directMatch = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                    take(writer->settleRatingPublication(writer->aliveToken(), offMatchIntent, offMatchAttempt,
                        d::RatingIntentState::Matching, true, {}, std::move(reply), false));
                });
                const auto directConflictMatch = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                    take(writer->settleRatingPublication(writer->aliveToken(), offMatchIntent, offMatchAttempt,
                        d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), false));
                });
                const auto directConflictPub = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                    take(writer->settleRatingPublication(writer->aliveToken(), offPubIntent, offPubAttempt,
                        d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), true));
                });
                require(!directMatch && directMatch.error().code == d::CoreErrorCode::StaleRevision
                    && !directConflictMatch && directConflictMatch.error().code == d::CoreErrorCode::StaleRevision
                    && !directConflictPub && directConflictPub.error().code == d::CoreErrorCode::StaleRevision,
                    "Direct settlements on unreachable offline root did not fail with StaleRevision");

                // Control on accessible root: remove missing files and replace the third externally.
                require(QFile::remove(ctlMissingMatch) && QFile::remove(ctlMissingPub),
                    "Could not remove accessible-root control files");
                const auto extRep = media(QDir(area), u"accessible-ext-rep.flac"_s);
                retag(extRep, "Accessible External Replacement", "9", {});
                require(std::rename(QFile::encodeName(extRep).constData(), QFile::encodeName(ctlReplacedPub).constData()) == 0,
                    "Could not replace accessible-root control file");
            }
            const auto awayBackupPath = QDir(silentOfflineAway).filePath(QString::fromStdString(offPubSideRel));
            const auto queryIntent = [&](std::int64_t idValue) {
                return coreSql(profile, generation,
                    "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                    "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                    {std::to_string(idValue)});
            };
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                waitRatingIdle(runtime);

                // Peer root must remain unstarved while silent-offline root is absent.
                const auto [peerEdit, peerState] = rateThroughRuntime(runtime, corePath, peerTrack, 93);
                require(peerState == d::RatingIntentState::Published,
                    "Silent-offline root starved rating on an available peer root");
                {
                    TagLib::FileRef ref(QFile::encodeName(peerTrack).constData(), false);
                    require(!ref.isNull() && ref.file()->properties().value("RATING") == TagLib::StringList("93"),
                        "Peer root did not write RATING=93 while silent-offline root was absent");
                }

                // Silent-offline Matching and Published journals must remain Pending (0, 0) with side/original intact.
                const auto offMatchRow = queryIntent(offMatchIntent);
                const auto offPubRow = queryIntent(offPubIntent);
                const auto offCancelRow = queryIntent(offCancelIntent);
                const auto offSupersedeRow = queryIntent(offSupersedeIntent);
                require(offMatchRow.size() == 1 && offMatchRow[0][0] == std::string("0") && offMatchRow[0][1] == std::string("0"),
                    "Silent-offline root settled Matching no-op as ExternalConflict instead of deferring");
                require(offPubRow.size() == 1 && offPubRow[0][0] == std::string("0") && offPubRow[0][1] == std::string("0"),
                    "Silent-offline root settled Published journal as ExternalConflict instead of deferring");
                require(offCancelRow.size() == 1 && offCancelRow[0][0] == std::string("9") && !offCancelRow[0][1].has_value(),
                    "Silent-offline root failed to preserve Cancelled no-op and clear its journal");
                require(offSupersedeRow.size() == 1 && offSupersedeRow[0][0] == std::string("8") && !offSupersedeRow[0][1].has_value(),
                    "Silent-offline root failed to preserve Superseded no-op and clear its journal");
                require(QFileInfo::exists(awayBackupPath) && digest(awayBackupPath) == offPubBackupDigest,
                    "Silent-offline deferral disturbed side/original");

                // Accessible-root controls must still settle genuinely as ExternalConflict (15, 1).
                for (const auto ctlId : {ctlMissingMatchIntent, ctlMissingPubIntent, ctlReplacedPubIntent}) {
                    const auto row = queryIntent(ctlId);
                    require(row.size() == 1 && row[0][0] == std::string("15") && row[0][1] == std::string("1"),
                        "Accessible-root missing or replaced file did not settle as ExternalConflict (15, 1)");
                }
                require(QFileInfo::exists(QFile::decodeName(ctlMissingBackup.c_str()))
                    && QFileInfo::exists(QFile::decodeName(ctlReplacedBackup.c_str())),
                    "Accessible-root ExternalConflict did not preserve side/original");

                // An unmounted mountpoint (different root inode), whether empty or containing
                // unrelated non-audio entries like .keep, must defer rather than settling
                // ExternalConflict, for both direct owner settlement and worker recovery.
                require(QDir().mkdir(silentOfflineRoot), "Could not create mountpoint stub");
                const auto keepFilePath = silentOfflineRoot + u"/.keep"_s;
                const auto noteFilePath = silentOfflineRoot + u"/README.txt"_s;
                {
                    QFile keepFile(keepFilePath);
                    QFile noteFile(noteFilePath);
                    require(keepFile.open(QIODevice::WriteOnly) && keepFile.write("placeholder") > 0
                        && noteFile.open(QIODevice::WriteOnly) && noteFile.write("unmounted") > 0,
                        "Could not write unrelated non-audio marker files inside unmounted mountpoint");
                }
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                waitRatingIdle(runtime);
                const auto mountMatchRow = queryIntent(offMatchIntent);
                const auto mountPubRow = queryIntent(offPubIntent);
                require(mountMatchRow.size() == 1 && mountMatchRow[0][0] == std::string("0") && mountMatchRow[0][1] == std::string("0")
                    && mountPubRow.size() == 1 && mountPubRow[0][0] == std::string("0") && mountPubRow[0][1] == std::string("0"),
                    "Unmounted mountpoint containing .keep settled deferred journals as ExternalConflict");
                runtime.stop();
            }
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto directKeepMatch = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                    take(writer->settleRatingPublication(writer->aliveToken(), offMatchIntent, offMatchAttempt,
                        d::RatingIntentState::Matching, true, {}, std::move(reply), false));
                });
                const auto directKeepConflictMatch = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                    take(writer->settleRatingPublication(writer->aliveToken(), offMatchIntent, offMatchAttempt,
                        d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), false));
                });
                const auto directKeepConflictPub = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                    take(writer->settleRatingPublication(writer->aliveToken(), offPubIntent, offPubAttempt,
                        d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), true));
                });
                require(!directKeepMatch && directKeepMatch.error().code == d::CoreErrorCode::StaleRevision
                    && !directKeepConflictMatch && directKeepConflictMatch.error().code == d::CoreErrorCode::StaleRevision
                    && !directKeepConflictPub && directKeepConflictPub.error().code == d::CoreErrorCode::StaleRevision,
                    "Direct settlements on unmounted mountpoint containing .keep did not fail with StaleRevision");
            }
            require(QFile::remove(silentOfflineRoot + u"/.keep"_s)
                && QFile::remove(silentOfflineRoot + u"/README.txt"_s),
                "Could not remove marker files from unmounted mountpoint stub");
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                waitRatingIdle(runtime);
                const auto emptyMountMatchRow = queryIntent(offMatchIntent);
                const auto emptyMountPubRow = queryIntent(offPubIntent);
                require(emptyMountMatchRow.size() == 1 && emptyMountMatchRow[0][0] == std::string("0") && emptyMountMatchRow[0][1] == std::string("0")
                    && emptyMountPubRow.size() == 1 && emptyMountPubRow[0][0] == std::string("0") && emptyMountPubRow[0][1] == std::string("0"),
                    "Unmounted empty mountpoint settled deferred journals as ExternalConflict");
                require(QDir().rmdir(silentOfflineRoot), "Could not remove empty mountpoint stub");

                require(std::ranges::none_of(runtime.notices, [](const QString &msg) {
                    return msg.contains(QChar(0x2014));
                }), "Silent-offline deferral notice contained an em-dash");

                // Restore the identical library directory and run an available scan with zero
                // ops_file_root_unavailable rows: recovery must wake and settle both automatically.
                require(QDir().rename(silentOfflineAway, silentOfflineRoot),
                    "Could not restore silent-offline library root directory");
                require(coreSql(profile, generation, "SELECT count(*) FROM ops_file_root_unavailable")[0][0] == std::string("0"),
                    "Expected zero ops_file_root_unavailable rows before restoring scan");
                runtime.scan(silentOfflineRoot);
                require(QTest::qWaitFor([&] {
                    const auto mRow = queryIntent(offMatchIntent);
                    const auto pRow = queryIntent(offPubIntent);
                    return mRow.size() == 1 && mRow[0][0] == std::string("11") && mRow[0][1] == std::string("1")
                        && pRow.size() == 1 && pRow[0][0] == std::string("12") && pRow[0][1] == std::string("1");
                }, 10000), "Available scan on restored root with zero unavailable rows did not settle Matching and Published");
                waitRatingIdle(runtime);
                require(QDir(silentOfflineRoot).entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                    "Restored silent-offline Published journal did not retire side/original");
                require(digest(offMatch) == offMatchDigest && digest(offPub) == offPubDigest,
                    "Restored silent-offline recovery altered file digests on disk");
                {
                    TagLib::FileRef refM(QFile::encodeName(offMatch).constData(), false);
                    TagLib::FileRef refP(QFile::encodeName(offPub).constData(), false);
                    require(!refM.isNull() && refM.file()->properties().value("RATING") == TagLib::StringList("85")
                        && !refP.isNull() && refP.file()->properties().value("RATING") == TagLib::StringList("87"),
                        "Restored silent-offline files did not preserve expected RATING tags 85 and 87");
                }
                runtime.stop();
            }
            for (const auto &backup : {ctlMissingBackup, ctlReplacedBackup}) {
                if (!backup.empty()) unlink(backup.c_str());
            }
            for (const auto &side : QDir(accessibleRoot).entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden))
                QDir(QDir(accessibleRoot).filePath(side)).removeRecursively();

            // Positive controls for changed-identity roots: a reorganized root retaining the
            // target's album subdirectory (even with zero audio files left) and a changed root
            // containing another recognized audio file must still finalize ExternalConflict.
            {
                const auto reorgRoot = area + u"/reorg-album-conflict"_s;
                const auto reorgPrev = area + u"/reorg-album-conflict-prev"_s;
                const auto reorgAlbum = reorgRoot + u"/album-a"_s;
                const auto audioPeerRoot = area + u"/changed-root-audio-conflict"_s;
                const auto audioPeerPrev = area + u"/changed-root-audio-conflict-prev"_s;
                require(QDir().mkpath(reorgAlbum) && QDir().mkpath(audioPeerRoot),
                    "Missing changed-root conflict control directories");
                const auto reorgFile = makeRated(reorgAlbum, u"solo.flac"_s, "Reorg Album Control", "1");
                const auto audioTarget = makeRated(audioPeerRoot, u"target.flac"_s, "Changed Root Target", "1");
                const auto audioSibling = makeRated(audioPeerRoot, u"sibling.flac"_s, "Changed Root Sibling", "2");
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.scan(reorgRoot);
                    runtime.scan(audioPeerRoot);
                    runtime.stop();
                }
                std::int64_t reorgIntent = 0, audioPeerIntent = 0;
                std::string reorgBackup, audioPeerBackup;
                {
                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    const auto stageOne = [&](const QString &filePath, std::string &backupOut) {
                        const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                            ratingCommand(corePath, filePath, id("edit"), 87)));
                        const auto intentId = outcome.ratingTargets.front().id;
                        const auto attemptId = id("edit");
                        take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptId,
                            d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                        auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot.toStdString());
                        require(stage.has_value(), "Could not prepare changed-root control mirror");
                        auto pub = scanner::RatingFilePublication::prepare(*stage);
                        require(pub.has_value() && pub->hasStage(), "Expected staged manifest for changed-root control");
                        backupOut = pub->originalBackupPath();
                        take(await<d::CoreResult<void>>([&](auto reply) {
                            take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                        }));
                        require(pub->publish() == scanner::RatingFilePublication::State::Published,
                            "Could not publish changed-root control fixture");
                        return intentId;
                    };
                    reorgIntent = stageOne(reorgFile, reorgBackup);
                    audioPeerIntent = stageOne(audioTarget, audioPeerBackup);

                    // Reorganize reorgRoot to a new root inode retaining the album-a directory, then delete solo.flac.
                    require(QDir().rename(reorgRoot, reorgPrev) && QDir().mkdir(reorgRoot)
                        && QDir().rename(reorgPrev + u"/album-a"_s, reorgAlbum) && QFile::remove(reorgFile),
                        "Could not reorganize album-retaining control root");
                    // Replace audioPeerRoot with a new root inode containing only sibling.flac (target.flac missing).
                    require(QDir().rename(audioPeerRoot, audioPeerPrev) && QDir().mkdir(audioPeerRoot)
                        && QFile::rename(audioPeerPrev + u"/sibling.flac"_s, audioSibling),
                        "Could not create changed-root audio-bearing control");
                }
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    waitRatingIdle(runtime);
                    const auto reorgRow = queryIntent(reorgIntent);
                    const auto audioRow = queryIntent(audioPeerIntent);
                    require(reorgRow.size() == 1 && reorgRow[0][0] == std::string("15") && reorgRow[0][1] == std::string("1"),
                        "Reorganized root retaining album subdirectory did not settle ExternalConflict (15, 1)");
                    require(audioRow.size() == 1 && audioRow[0][0] == std::string("15") && audioRow[0][1] == std::string("1"),
                        "Changed root containing another recognized audio file did not settle ExternalConflict (15, 1)");
                    runtime.stop();
                }
                for (const auto &backup : {reorgBackup, audioPeerBackup}) {
                    if (!backup.empty()) unlink(backup.c_str());
                }
                for (const auto &dirPath : {reorgAlbum, audioPeerPrev}) {
                    for (const auto &side : QDir(dirPath).entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden))
                        QDir(QDir(dirPath).filePath(side)).removeRecursively();
                }
            }

            // A same-named album directory with a distinct inode under an unmounted volume
            // (containing only non-audio files such as album/README.txt) must defer both direct
            // settlement and worker recovery, then settle cleanly once the original volume returns.
            {
                const auto nestedRoot = area + u"/nested-unmounted-root"_s;
                const auto nestedAway = area + u"/nested-unmounted-root-away"_s;
                const auto nestedAlbum = nestedRoot + u"/album"_s;
                require(QDir().mkpath(nestedAlbum), "Could not create nested unmounted-volume root");
                const auto nestedMatch = makeRated(nestedAlbum, u"match.flac"_s, "Nested Unmounted Match", "1");
                const auto nestedPub = makeRated(nestedAlbum, u"pub.flac"_s, "Nested Unmounted Pub", "2");
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.scan(nestedRoot);
                    runtime.stop();
                }
                const auto nestedMatchDigest = digest(nestedMatch);
                std::int64_t nestedMatchIntent = 0, nestedPubIntent = 0;
                std::string nestedMatchAttempt, nestedPubAttempt, nestedPubBackupRel;
                QByteArray nestedPubDigest, nestedPubBackupDigest;
                {
                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    const auto stageNoOp = [&](const QString &filePath, std::string &attemptOut) {
                        const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                            ratingCommand(corePath, filePath, id("edit"), 85)));
                        const auto intentId = outcome.ratingTargets.front().id;
                        attemptOut = id("edit");
                        take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptOut,
                            d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                        auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptOut, stageRoot.toStdString());
                        require(stage.has_value(), "Could not prepare nested unmounted no-op mirror");
                        auto pub = scanner::RatingFilePublication::prepare(*stage);
                        require(pub.has_value() && !pub->hasStage(), "Expected no-op manifest for nested unmounted test");
                        take(await<d::CoreResult<void>>([&](auto reply) {
                            take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                        }));
                        return intentId;
                    };
                    const auto stagePublished = [&](const QString &filePath, std::string &attemptOut, std::string &backupOut) {
                        const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                            ratingCommand(corePath, filePath, id("edit"), 87)));
                        const auto intentId = outcome.ratingTargets.front().id;
                        attemptOut = id("edit");
                        take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptOut,
                            d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                        auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptOut, stageRoot.toStdString());
                        require(stage.has_value(), "Could not prepare nested unmounted published mirror");
                        auto pub = scanner::RatingFilePublication::prepare(*stage);
                        require(pub.has_value() && pub->hasStage(), "Expected staged manifest for nested unmounted test");
                        backupOut = pub->originalBackupPath();
                        take(await<d::CoreResult<void>>([&](auto reply) {
                            take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                        }));
                        require(pub->publish() == scanner::RatingFilePublication::State::Published,
                            "Could not publish nested unmounted fixture");
                        return intentId;
                    };
                    std::string nestedPubBackup;
                    nestedMatchIntent = stageNoOp(nestedMatch, nestedMatchAttempt);
                    nestedPubIntent = stagePublished(nestedPub, nestedPubAttempt, nestedPubBackup);
                    nestedPubBackupRel = QDir(nestedRoot).relativeFilePath(QFile::decodeName(nestedPubBackup.c_str())).toStdString();
                    nestedPubDigest = digest(nestedPub);
                    nestedPubBackupDigest = digest(QFile::decodeName(nestedPubBackup.c_str()));

                    require(QDir().rename(nestedRoot, nestedAway) && QDir().mkpath(nestedAlbum),
                        "Could not swap nested root with distinct-inode album stub");
                    QFile readme(nestedAlbum + u"/README.txt"_s);
                    require(readme.open(QIODevice::WriteOnly) && readme.write("unmounted album placeholder") > 0,
                        "Could not write album/README.txt under unmounted stub");
                    require(coreSql(profile, generation, "SELECT count(*) FROM ops_file_root_unavailable")[0][0] == std::string("0"),
                        "Expected zero ops_file_root_unavailable rows for nested album stub test");

                    const auto directMatch = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), nestedMatchIntent, nestedMatchAttempt,
                            d::RatingIntentState::Matching, true, {}, std::move(reply), false));
                    });
                    const auto directConflictMatch = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), nestedMatchIntent, nestedMatchAttempt,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), false));
                    });
                    const auto directConflictPub = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), nestedPubIntent, nestedPubAttempt,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), true));
                    });
                    require(!directMatch && directMatch.error().code == d::CoreErrorCode::StaleRevision
                        && !directConflictMatch && directConflictMatch.error().code == d::CoreErrorCode::StaleRevision
                        && !directConflictPub && directConflictPub.error().code == d::CoreErrorCode::StaleRevision,
                        "Direct settlements on distinct-inode album/README.txt stub did not defer with StaleRevision");
                }
                const auto nestedAwayBackup = QDir(nestedAway).filePath(QString::fromStdString(nestedPubBackupRel));
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    waitRatingIdle(runtime);
                    const auto matchRow = queryIntent(nestedMatchIntent);
                    const auto pubRow = queryIntent(nestedPubIntent);
                    require(matchRow.size() == 1 && matchRow[0][0] == std::string("0") && matchRow[0][1] == std::string("0")
                        && pubRow.size() == 1 && pubRow[0][0] == std::string("0") && pubRow[0][1] == std::string("0"),
                        "Worker recovery settled distinct-inode album/README.txt stub instead of deferring");
                    require(QFileInfo::exists(nestedAwayBackup) && digest(nestedAwayBackup) == nestedPubBackupDigest,
                        "Deferred nested unmounted recovery disturbed side/original");

                    require(QDir(nestedRoot).removeRecursively() && QDir().rename(nestedAway, nestedRoot),
                        "Could not restore nested root after album/README.txt deferral");
                    runtime.scan(nestedRoot);
                    require(QTest::qWaitFor([&] {
                        const auto mRow = queryIntent(nestedMatchIntent);
                        const auto pRow = queryIntent(nestedPubIntent);
                        return mRow.size() == 1 && mRow[0][0] == std::string("11") && mRow[0][1] == std::string("1")
                            && pRow.size() == 1 && pRow[0][0] == std::string("12") && pRow[0][1] == std::string("1");
                    }, 10000), "Restored nested root scan did not settle Matching and Published");
                    waitRatingIdle(runtime);
                    require(QDir(nestedAlbum).entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                        "Restored nested Published journal did not retire side/original");
                    require(digest(nestedMatch) == nestedMatchDigest && digest(nestedPub) == nestedPubDigest,
                        "Restored nested recovery altered file digests on disk");
                    {
                        TagLib::FileRef refM(QFile::encodeName(nestedMatch).constData(), false);
                        TagLib::FileRef refP(QFile::encodeName(nestedPub).constData(), false);
                        require(!refM.isNull() && refM.file()->properties().value("RATING") == TagLib::StringList("85")
                            && !refP.isNull() && refP.file()->properties().value("RATING") == TagLib::StringList("87"),
                            "Restored nested files did not preserve RATING 85 and 87");
                    }
                    runtime.stop();
                }
            }

            // Direct CoreScanStore driver for testing completed scans without worker wakeup and
            // for deterministic concurrent placement version races.
            const auto runDirectCoreScan = [&](d::DomainCoordinator &writer, const QString &rootDir,
                bool forceFull, const std::function<void()> &onEnumerating = {},
                const std::function<void()> &onPlacementsReady = {}) -> QString {
                Database cfg("direct-core-scan-" + id("cfg"));
                require(cfg.open(area.toStdString() + "/" + id("cfg") + ".sqlite"),
                    "Could not open CoreScanStore configuration database");
                CoreScanStore store(corePath, cfg);
                store.bind(writer);
                store.beginSession();

                auto delivery = std::make_shared<ScanDelivery>();
                ScanPipeline::Options options;
                options.walkerThreads = 2;
                options.lowPriority = false;
                options.forceFullRescan = forceFull;
                options.delivery = delivery;

                auto pipeline = std::make_unique<ScanPipeline>(rootDir.toStdString(), 0, std::unordered_map<std::string, TrackFingerprint>{}, options);

                QString scanFailure;
                QString incompleteReason;
                bool rootUnavailable = false;
                bool done = false;
                QEventLoop loop;
                auto *ownerLoop = &muzaiten::native::EventLoop::requireCurrent();
                muzaiten::native::AliveGuard ctxAlive;
                const auto ctxTok = ctxAlive.token();
                const auto invokeSyncOnOwner = [&](std::function<void()> fn) {
                    std::promise<void> p;
                    auto f = p.get_future();
                    ownerLoop->post([fn = std::move(fn), p = std::move(p)]() mutable {
                        if (fn) fn();
                        p.set_value();
                    });
                    f.wait();
                };
                if (onPlacementsReady) {
                    pipeline->filePlacementsReady.connect(ctxTok,
                        [&, ran = false](const ScanFileChanges &) mutable {
                            if (!ran) {
                                ran = true;
                                invokeSyncOnOwner([&] { onPlacementsReady(); });
                            }
                        });
                }
                const auto run = store.attach(pipeline.get(), ScanStore::Kind::Directory, rootDir.toStdString(), 0, delivery);
                store.failed.connect(ctxTok, [&](std::uint64_t, const std::string &err) {
                    if (scanFailure.isEmpty()) scanFailure = QString::fromStdString(err);
                });
                pipeline->fingerprintsUnavailable.connect(ctxTok, [&, ownerLoop, ctxTok](const std::string &err) {
                    muzaiten::native::postGuarded(*ownerLoop, ctxTok, [&, err]() {
                        if (scanFailure.isEmpty()) scanFailure = QString::fromStdString(err);
                    });
                });
                pipeline->enumerationIncomplete.connect(ctxTok,
                    [&, ownerLoop, ctxTok](const std::string &reason, bool unavail) {
                        muzaiten::native::postGuarded(*ownerLoop, ctxTok, [&, reason, unavail]() {
                            incompleteReason = QString::fromStdString(reason);
                            rootUnavailable = unavail;
                        });
                    });
                if (onEnumerating) {
                    pipeline->progress.connect(ctxTok,
                        [&, ran = false](std::int64_t, std::int64_t, std::int64_t, const std::string &phase) mutable {
                            if (!ran && phase == "enumerating") {
                                ran = true;
                                invokeSyncOnOwner([&] { onEnumerating(); });
                            }
                        });
                }
                pipeline->finished.connect(ctxTok,
                    [&, ownerLoop, ctxTok](std::int64_t, std::int64_t, std::int64_t, bool canceled) {
                        muzaiten::native::postGuarded(*ownerLoop, ctxTok, [&, canceled]() {
                            store.whenCommitted([&, canceled] {
                                const bool stopped = canceled || delivery->state().closed;
                                auto availability = ScanRootAvailability::Unobserved;
                                if (!stopped && scanFailure.isEmpty()) {
                                    if (incompleteReason.isEmpty()) availability = ScanRootAvailability::Available;
                                    else if (rootUnavailable) availability = ScanRootAvailability::Unavailable;
                                }
                                store.stampRoot(run, (!scanFailure.isEmpty() ? scanFailure
                                    : stopped ? u"Canceled"_s : incompleteReason).toStdString(), availability);
                                store.whenCommitted([&] {
                                    done = true;
                                    loop.quit();
                                });
                            });
                        });
                    });
                std::jthread thread([&pipeline]() { pipeline->run(); });
                QTimer::singleShot(20000, &loop, &QEventLoop::quit);
                if (!done) loop.exec();
                ctxAlive.invalidate();
                if (thread.joinable()) thread.join();
                pipeline.reset();
                store.endSession();
                require(done, "Direct CoreScanStore scan timed out");
                return scanFailure;
            };

            // A replacement root whose only sibling audio lies beyond the bounded pre-scan probe
            // (depth 17 or in the last of 1,100 directories) must defer before a scan, then settle
            // missing targets cleanly to ExternalConflict (15, 1) once a full available scan confirms
            // the replacement root identity, both directly and across worker restart.
            {
                const auto stagePendingPair = [&](d::DomainCoordinator &writer, const QString &matchFile,
                    const QString &pubFile, std::string &matchAttempt, std::string &pubAttempt,
                    std::string &pubBackup) -> std::pair<std::int64_t, std::int64_t> {
                    const auto mOut = take(submit<d::CoreCommandOutcome>(writer,
                        ratingCommand(corePath, matchFile, id("edit"), 85)));
                    const auto mId = mOut.ratingTargets.front().id;
                    matchAttempt = id("edit");
                    take(submit<d::CoreCommandOutcome>(writer, d::CoreCommand{matchAttempt,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, mId, {}}, {}}));
                    auto mStage = scanner::prepareCoreRatingMirror(corePath, mId, matchAttempt, stageRoot.toStdString());
                    require(mStage.has_value(), "Could not prepare replacement-root no-op mirror");
                    auto mPub = scanner::RatingFilePublication::prepare(*mStage);
                    require(mPub.has_value() && !mPub->hasStage(), "Expected no-op manifest for replacement-root test");
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer.recordRatingJournal(writer.aliveToken(), mStage->claim(), mPub->manifest(), std::move(reply)));
                    }));

                    const auto pOut = take(submit<d::CoreCommandOutcome>(writer,
                        ratingCommand(corePath, pubFile, id("edit"), 87)));
                    const auto pId = pOut.ratingTargets.front().id;
                    pubAttempt = id("edit");
                    take(submit<d::CoreCommandOutcome>(writer, d::CoreCommand{pubAttempt,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, pId, {}}, {}}));
                    auto pStage = scanner::prepareCoreRatingMirror(corePath, pId, pubAttempt, stageRoot.toStdString());
                    require(pStage.has_value(), "Could not prepare replacement-root published mirror");
                    auto pPub = scanner::RatingFilePublication::prepare(*pStage);
                    require(pPub.has_value() && pPub->hasStage(), "Expected staged manifest for replacement-root test");
                    pubBackup = pPub->originalBackupPath();
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer.recordRatingJournal(writer.aliveToken(), pStage->claim(), pPub->manifest(), std::move(reply)));
                    }));
                    require(pPub->publish() == scanner::RatingFilePublication::State::Published,
                        "Could not publish replacement-root fixture");
                    return {mId, pId};
                };

                // Depth 17 sibling FLAC under a replacement root.
                const auto deepRoot = area + u"/deep17-replacement-root"_s;
                const auto deepPrev = area + u"/deep17-replacement-prev"_s;
                require(QDir().mkpath(deepRoot), "Could not create depth-17 root");
                const auto deepMatch = makeRated(deepRoot, u"target-match.flac"_s, "Deep17 Match", "1");
                const auto deepPub = makeRated(deepRoot, u"target-pub.flac"_s, "Deep17 Pub", "2");
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.scan(deepRoot);
                    runtime.stop();
                }
                std::string deepMatchAttempt, deepPubAttempt, deepPubBackup;
                std::int64_t deepMatchIntent = 0, deepPubIntent = 0;
                {
                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    std::tie(deepMatchIntent, deepPubIntent) = stagePendingPair(
                        *writer, deepMatch, deepPub, deepMatchAttempt, deepPubAttempt, deepPubBackup);
                    require(QDir().rename(deepRoot, deepPrev), "Could not move original depth-17 root");
                    QString deepNested = deepRoot;
                    for (int level = 1; level <= 17; ++level)
                        deepNested += u"/d%1"_s.arg(level, 2, 10, QChar('0'));
                    require(QDir().mkpath(deepNested), "Could not create depth-17 directory hierarchy");
                    makeRated(deepNested, u"sibling.flac"_s, "Deep17 Sibling", "3");

                    const auto preDirectMatch = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), deepMatchIntent, deepMatchAttempt,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), false));
                    });
                    const auto preDirectPub = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), deepPubIntent, deepPubAttempt,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), true));
                    });
                    require(!preDirectMatch && preDirectMatch.error().code == d::CoreErrorCode::StaleRevision
                        && !preDirectPub && preDirectPub.error().code == d::CoreErrorCode::StaleRevision,
                        "Pre-scan depth-17 replacement root did not defer direct settlement with StaleRevision");
                }
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    waitRatingIdle(runtime);
                    const auto preMatchRow = queryIntent(deepMatchIntent);
                    const auto prePubRow = queryIntent(deepPubIntent);
                    require(preMatchRow.size() == 1 && preMatchRow[0][0] == std::string("0") && preMatchRow[0][1] == std::string("0")
                        && prePubRow.size() == 1 && prePubRow[0][0] == std::string("0") && prePubRow[0][1] == std::string("0"),
                        "Pre-scan depth-17 replacement root did not defer worker recovery");

                    runtime.scan(deepRoot);
                    require(coreSql(profile, generation,
                        "SELECT count(*) FROM ops_file_root_unavailable u JOIN ops_file_root r ON r.root=u.root "
                        "WHERE r.absolute_path=?1", {deepRoot.toStdString()})[0][0] == std::string("0"),
                        "Available depth-17 scan left ops_file_root_unavailable set");
                    require(QTest::qWaitFor([&] {
                        const auto mRow = queryIntent(deepMatchIntent);
                        const auto pRow = queryIntent(deepPubIntent);
                        return mRow.size() == 1 && mRow[0][0] == std::string("15") && mRow[0][1] == std::string("1")
                            && pRow.size() == 1 && pRow[0][0] == std::string("15") && pRow[0][1] == std::string("1");
                    }, 10000), "Post-scan depth-17 replacement root did not settle missing targets to ExternalConflict (15, 1)");
                    waitRatingIdle(runtime);
                    runtime.stop();
                }
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    waitRatingIdle(runtime);
                    const auto postMatchRow = queryIntent(deepMatchIntent);
                    const auto postPubRow = queryIntent(deepPubIntent);
                    require(postMatchRow.size() == 1 && postMatchRow[0][0] == std::string("15") && postMatchRow[0][1] == std::string("1")
                        && postPubRow.size() == 1 && postPubRow[0][0] == std::string("15") && postPubRow[0][1] == std::string("1"),
                        "Depth-17 replacement root receipts did not remain cleanly settled across restart");
                    runtime.stop();
                }

                // Depth-1 wide replacement root: 1,100 album directories with the only FLAC in the
                // last directory returned by kernel readdir order.
                const auto wideRoot = area + u"/wide1100-replacement-root"_s;
                const auto widePrev = area + u"/wide1100-replacement-prev"_s;
                require(QDir().mkpath(wideRoot), "Could not create wide-1100 root");
                const auto wideMatch = makeRated(wideRoot, u"target-match.flac"_s, "Wide1100 Match", "1");
                const auto widePub = makeRated(wideRoot, u"target-pub.flac"_s, "Wide1100 Pub", "2");
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.scan(wideRoot);
                    runtime.stop();
                }
                std::string wideMatchAttempt, widePubAttempt, widePubBackup;
                std::int64_t wideMatchIntent = 0, widePubIntent = 0;
                {
                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    std::tie(wideMatchIntent, widePubIntent) = stagePendingPair(
                        *writer, wideMatch, widePub, wideMatchAttempt, widePubAttempt, widePubBackup);
                    require(QDir().rename(wideRoot, widePrev) && QDir().mkdir(wideRoot),
                        "Could not replace wide-1100 root");
                    for (int idx = 1; idx <= 1100; ++idx) {
                        require(QDir().mkdir(wideRoot + u"/album-%1"_s.arg(idx, 4, 10, QChar('0'))),
                            "Could not create wide-1100 album directory");
                    }
                    std::string lastEnumeratedDir;
                    {
                        DIR *dir = opendir(QFile::encodeName(wideRoot).constData());
                        require(dir != nullptr, "Could not enumerate wide-1100 replacement root");
                        const auto closeDir = qScopeGuard([&] { closedir(dir); });
                        while (const dirent *entry = readdir(dir)) {
                            const std::string_view name(entry->d_name);
                            if (name == "." || name == "..") continue;
                            lastEnumeratedDir = std::string(name);
                        }
                    }
                    require(!lastEnumeratedDir.empty(), "Could not identify last enumerated directory in wide-1100 root");
                    makeRated(wideRoot + u"/"_s + QString::fromStdString(lastEnumeratedDir),
                        u"sibling.flac"_s, "Wide1100 Sibling", "3");

                    const auto preDirectMatch = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), wideMatchIntent, wideMatchAttempt,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), false));
                    });
                    const auto preDirectPub = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), widePubIntent, widePubAttempt,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), true));
                    });
                    require(!preDirectMatch && preDirectMatch.error().code == d::CoreErrorCode::StaleRevision
                        && !preDirectPub && preDirectPub.error().code == d::CoreErrorCode::StaleRevision,
                        "Pre-scan wide-1100 replacement root did not defer direct settlement with StaleRevision");
                }
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    waitRatingIdle(runtime);
                    const auto preMatchRow = queryIntent(wideMatchIntent);
                    const auto prePubRow = queryIntent(widePubIntent);
                    require(preMatchRow.size() == 1 && preMatchRow[0][0] == std::string("0") && preMatchRow[0][1] == std::string("0")
                        && prePubRow.size() == 1 && prePubRow[0][0] == std::string("0") && prePubRow[0][1] == std::string("0"),
                        "Pre-scan wide-1100 replacement root did not defer worker recovery");
                    runtime.stop();
                }
                {
                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    const auto walkOnlyErr = runDirectCoreScan(*writer, wideRoot, false);
                    require(walkOnlyErr.isEmpty(), "Direct walk-only native scan of wide-1100 replacement root failed: " + walkOnlyErr.toStdString());
                    const auto uncapturedMatch = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), wideMatchIntent, wideMatchAttempt,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), false));
                    });
                    require(!uncapturedMatch && uncapturedMatch.error().code == d::CoreErrorCode::StaleRevision,
                        "Walk-only wide-1100 scan confirmed replacement root before capturing any valid audio file");

                    const auto scanErr = runDirectCoreScan(*writer, wideRoot, true);
                    require(scanErr.isEmpty(), "Direct native scan of wide-1100 replacement root failed: " + scanErr.toStdString());
                    require(coreSql(profile, generation,
                        "SELECT count(*) FROM ops_file_root_unavailable u JOIN ops_file_root r ON r.root=u.root "
                        "WHERE r.absolute_path=?1", {wideRoot.toStdString()})[0][0] == std::string("0"),
                        "Available wide-1100 scan left ops_file_root_unavailable set");

                    // Direct owner settlement must now succeed immediately after the available scan captures audio.
                    const auto postDirectMatch = take(await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), wideMatchIntent, wideMatchAttempt,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), false));
                    }));
                    require(postDirectMatch.disposition == d::RatingIntentState::ExternalConflict,
                        "Direct owner settlement did not finalize ExternalConflict after wide-1100 available scan");
                    const auto mRow = queryIntent(wideMatchIntent);
                    require(mRow.size() == 1 && mRow[0][0] == std::string("15") && mRow[0][1] == std::string("1"),
                        "Direct owner settlement of wide-1100 no-op did not persist (15, 1)");
                }
                {
                    // Worker restart after the available scan must settle the remaining published journal.
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    waitRatingIdle(runtime);
                    const auto pRow = queryIntent(widePubIntent);
                    require(pRow.size() == 1 && pRow[0][0] == std::string("15") && pRow[0][1] == std::string("1"),
                        "Worker restart did not settle wide-1100 published journal to ExternalConflict (15, 1)");
                    runtime.stop();
                }
                for (const auto &dirPath : {deepPrev, widePrev}) {
                    QDir(dirPath).removeRecursively();
                }
                QDir(wideRoot).removeRecursively();
                QDir(deepRoot).removeRecursively();
            }

            // Concurrent placement version advance during a forced directory scan (such as rating
            // recovery settling a pending 87 publication on remount) must revalidate and retry the
            // stale placement batch rather than failing the foreground scan, while obsolete scan
            // epochs must still be rejected.
            {
                const auto raceRoot = area + u"/remount-scan-race-root"_s;
                require(QDir().mkpath(raceRoot), "Could not create remount-scan-race root");
                const auto raceTrack = makeRated(raceRoot, u"track.flac"_s, "Remount Scan Race", "1");
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.scan(raceRoot);
                    runtime.stop();
                }
                {
                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                        ratingCommand(corePath, raceTrack, id("edit"), 87)));
                    const auto raceIntent = outcome.ratingTargets.front().id;
                    const auto raceAttempt = id("edit");
                    take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{raceAttempt,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, raceIntent, {}}, {}}));
                    auto stage = scanner::prepareCoreRatingMirror(corePath, raceIntent, raceAttempt, stageRoot.toStdString());
                    require(stage.has_value(), "Could not prepare remount-scan-race mirror");
                    auto pub = scanner::RatingFilePublication::prepare(*stage);
                    require(pub.has_value() && pub->hasStage(), "Expected staged manifest for remount-scan-race");
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                    }));
                    require(pub->publish() == scanner::RatingFilePublication::State::Published,
                        "Could not publish remount-scan-race fixture");

                    // Prepare the verified published read to submit concurrently after ScanPipeline
                    // loads its initial placement snapshot (version 1) and before UpdateFilePlacements.
                    Track publishedTrack;
                    MetadataBlob::FullMetadata publishedMeta;
                    const auto observed = TagReader().readObserved(pub->path(), pub->preparedFile().signature,
                        publishedTrack, publishedMeta);
                    require(observed.has_value(), "Could not read published remount-scan-race file");
                    const auto encoded = MetadataBlob::encode(publishedMeta);
                    publishedTrack.fullMetadataBlob = encoded.data;
                    publishedTrack.fullMetadataRawSize = encoded.rawSize;
                    const auto proofContent = d::binding::FileContentProof::readVerified(
                        raceRoot.toStdString(), "track.flac", *observed, publishedTrack,
                        rawToHex(pub->outputDigest()));
                    require(proofContent != nullptr, "Could not build verified content proof for remount-scan-race");
                    const auto publishedRead = std::make_shared<d::RatingPublicationRead>(
                        d::RatingPublicationRead{*observed, muzaiten::scanner::fileTagCaptureFromTrack(publishedTrack),
                            proofContent});

                    const auto scanErr = runDirectCoreScan(*writer, raceRoot, true, [&] {
                        const auto settled = take(await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                            take(writer->settleRatingPublication(writer->aliveToken(), raceIntent, raceAttempt,
                                d::RatingIntentState::Published, true, publishedRead, std::move(reply), true));
                        }));
                        require(settled.disposition == d::RatingIntentState::Published,
                            "Concurrent rating settlement did not finish Published during forced scan");
                    });
                    require(scanErr.isEmpty(),
                        "Forced scan failed on concurrent placement version advance: " + scanErr.toStdString());
                    require(pub->retireOriginal(), "Could not retire remount-scan-race original");
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer->finishRatingRetirement(writer->aliveToken(), raceIntent, raceAttempt, std::move(reply)));
                    }));

                    const auto raceRow = queryIntent(raceIntent);
                    require(raceRow.size() == 1 && raceRow[0][0] == std::string("12") && raceRow[0][1] == std::string("1"),
                        "Remount-scan-race journal did not settle to Published (12, 1)");
                    const auto failureCount = coreSql(profile, generation,
                        "SELECT count(*) FROM ops_file_failure f JOIN ops_file_placement p ON p.file_rid=f.file_rid "
                        "JOIN ops_file_root r ON r.root=p.root WHERE r.absolute_path=?1",
                        {raceRoot.toStdString()})[0][0];
                    require(failureCount == std::string("0"),
                        "Retried forced scan left ops_file_failure rows");

                    // Negative control: an obsolete scan epoch must still be rejected without retrying.
                    const auto obsoleteErr = runDirectCoreScan(*writer, raceRoot, true, [&] {
                        take(submit<d::CoreCommandOutcome>(*writer,
                            d::CoreCommand{id("scan"), d::BeginFileScan{raceRoot.toStdString()}, {}}));
                    });
                    require(obsoleteErr == u"File scan is obsolete"_s,
                        "Obsolete scan epoch was not rejected: " + obsoleteErr.toStdString());
                }

                // Repeated runtime startup remount-rescan trials alongside pending 87 recovery.
                for (int trial = 0; trial < 4; ++trial) {
                    const auto trialRoot = area + u"/remount-trial-%1"_s.arg(trial);
                    const auto trialAway = area + u"/remount-trial-%1-away"_s.arg(trial);
                    require(QDir().mkpath(trialRoot), "Could not create remount trial root");
                    const auto trialTrack = makeRated(trialRoot, u"track.flac"_s, "Remount Trial", "1");
                    {
                        ScanRuntime runtime(profile, generation);
                        runtime.scan(trialRoot);
                        runtime.stop();
                    }
                    std::int64_t trialIntent = 0;
                    {
                        auto writer = open(path, d::DomainOpen::ExistingPair);
                        const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                            ratingCommand(corePath, trialTrack, id("edit"), 87)));
                        trialIntent = outcome.ratingTargets.front().id;
                        const auto attempt = id("edit");
                        take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attempt,
                            d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, trialIntent, {}}, {}}));
                        auto stage = scanner::prepareCoreRatingMirror(corePath, trialIntent, attempt, stageRoot.toStdString());
                        require(stage.has_value(), "Could not prepare remount trial mirror");
                        auto pub = scanner::RatingFilePublication::prepare(*stage);
                        require(pub.has_value() && pub->hasStage(), "Expected staged manifest for remount trial");
                        take(await<d::CoreResult<void>>([&](auto reply) {
                            take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                        }));
                        require(pub->publish() == scanner::RatingFilePublication::State::Published,
                            "Could not publish remount trial fixture");
                        require(QDir().rename(trialRoot, trialAway) && QDir().mkdir(trialRoot),
                            "Could not swap remount trial stub");
                        QFile keep(trialRoot + u"/.keep"_s);
                        require(keep.open(QIODevice::WriteOnly) && keep.write("stub") > 0,
                            "Could not write .keep stub for remount trial");
                    }
                    require(QDir(trialRoot).removeRecursively() && QDir().rename(trialAway, trialRoot),
                        "Could not restore remount trial root");
                    {
                        ScanRuntime runtime(profile, generation);
                        runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                        const auto scanOutcome = runtime.scan(trialRoot, true);
                        require(scanOutcome.error.empty(),
                            "Forced scan on remount trial failed: " + scanOutcome.error);
                        require(QTest::qWaitFor([&] {
                            const auto row = queryIntent(trialIntent);
                            return row.size() == 1 && row[0][0] == std::string("12") && row[0][1] == std::string("1");
                        }, 10000), "Remount trial did not settle Published (12, 1)");
                        waitRatingIdle(runtime);
                        runtime.stop();
                    }
                }
            }

            const auto execCoreSql = [&](const std::string &sql, const std::vector<std::string> &binds = {}) {
                const auto dbPath = QDir(QString::fromStdString(profile.profile().data)).filePath(
                    u"generations/"_s + QString::fromStdString(generation.text()) + u"/core.sqlite"_s);
                sqlite3 *raw = nullptr;
                require(sqlite3_open_v2(QFile::encodeName(dbPath).constData(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK,
                    "Cannot open Core SQLite for fixture state update");
                const auto closeRaw = qScopeGuard([&] { sqlite3_close(raw); });
                sqlite3_stmt *stmt = nullptr;
                require(sqlite3_prepare_v2(raw, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK, sqlite3_errmsg(raw));
                const auto fin = qScopeGuard([&] { sqlite3_finalize(stmt); });
                for (std::size_t idx = 0; idx < binds.size(); ++idx) {
                    require(sqlite3_bind_text(stmt, static_cast<int>(idx + 1), binds[idx].data(),
                        static_cast<int>(binds[idx].size()), SQLITE_TRANSIENT) == SQLITE_OK, sqlite3_errmsg(raw));
                }
                require(sqlite3_step(stmt) == SQLITE_DONE, sqlite3_errmsg(raw));
            };

            // A failed sibling capture retained from an earlier root identity must not confirm
            // that earlier offline root when exposed again with only non-audio placeholders.
            {
                const auto fsRoot = area + u"/failed-sibling-root"_s;
                const auto fsRootA = area + u"/failed-sibling-root-a"_s;
                const auto fsRootB = area + u"/failed-sibling-root-b"_s;
                require(QDir().mkpath(fsRoot), "Could not create failed-sibling root A");
                makeRated(fsRoot, u"sibling.flac"_s, "Failed Sibling A", "1");
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.scan(fsRoot);
                    runtime.stop();
                }
                struct stat rootAStat {};
                require(lstat(QFile::encodeName(fsRoot).constData(), &rootAStat) == 0,
                    "Could not stat failed-sibling root A");

                // Replace A with B containing valid album tracks and an unreadable sibling.flac.
                require(QDir().rename(fsRoot, fsRootA) && QDir().mkpath(fsRoot + u"/album"_s),
                    "Could not create failed-sibling root B");
                const auto fsMatch = makeRated(fsRoot + u"/album"_s, u"match.flac"_s, "Failed Sibling Match", "1");
                const auto fsPub = makeRated(fsRoot + u"/album"_s, u"pub.flac"_s, "Failed Sibling Pub", "2");
                {
                    QFile badSibling(fsRoot + u"/sibling.flac"_s);
                    require(badSibling.open(QIODevice::WriteOnly | QIODevice::Truncate)
                        && badSibling.write("corrupt non-audio sibling payload") > 0,
                        "Could not write unreadable sibling.flac on root B");
                }
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.scan(fsRoot);
                    runtime.stop();
                }
                const auto sibRows = coreSql(profile, generation,
                    "SELECT p.present, p.version, c.version, w.root_inode, "
                    "EXISTS(SELECT 1 FROM ops_file_failure f WHERE f.file_rid=p.file_rid AND f.version=p.version) "
                    "FROM ops_file_placement p JOIN ops_file_root r ON r.root=p.root "
                    "JOIN ops_file_capture c ON c.file_rid=p.file_rid "
                    "JOIN ops_binding_content w ON w.file_rid=c.file_rid AND w.version=c.version "
                    "WHERE r.absolute_path=?1 AND p.relative_path='sibling.flac'", {fsRoot.toStdString()});
                require(sibRows.size() == 1 && sibRows[0][0] == std::string("1")
                    && sibRows[0][1] != sibRows[0][2]
                    && sibRows[0][3] == std::to_string(rootAStat.st_ino)
                    && sibRows[0][4] == std::string("1"),
                    "Failed sibling did not retain stale root A capture behind a current read failure");

                const auto fsMatchDigest = digest(fsMatch);
                std::int64_t fsMatchIntent = 0, fsPubIntent = 0;
                std::string fsMatchAttempt, fsPubAttempt, fsPubBackupRel;
                QByteArray fsPubDigest, fsPubBackupDigest;
                {
                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    const auto mOut = take(submit<d::CoreCommandOutcome>(*writer,
                        ratingCommand(corePath, fsMatch, id("edit"), 85)));
                    fsMatchIntent = mOut.ratingTargets.front().id;
                    fsMatchAttempt = id("edit");
                    take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{fsMatchAttempt,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, fsMatchIntent, {}}, {}}));
                    auto mStage = scanner::prepareCoreRatingMirror(corePath, fsMatchIntent, fsMatchAttempt, stageRoot.toStdString());
                    require(mStage.has_value(), "Could not prepare failed-sibling 85 mirror");
                    auto mPub = scanner::RatingFilePublication::prepare(*mStage);
                    require(mPub.has_value() && !mPub->hasStage(), "Expected no-op manifest for failed-sibling 85");
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer->recordRatingJournal(writer->aliveToken(), mStage->claim(), mPub->manifest(), std::move(reply)));
                    }));

                    const auto pOut = take(submit<d::CoreCommandOutcome>(*writer,
                        ratingCommand(corePath, fsPub, id("edit"), 87)));
                    fsPubIntent = pOut.ratingTargets.front().id;
                    fsPubAttempt = id("edit");
                    take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{fsPubAttempt,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, fsPubIntent, {}}, {}}));
                    auto pStage = scanner::prepareCoreRatingMirror(corePath, fsPubIntent, fsPubAttempt, stageRoot.toStdString());
                    require(pStage.has_value(), "Could not prepare failed-sibling 87 mirror");
                    auto pPub = scanner::RatingFilePublication::prepare(*pStage);
                    require(pPub.has_value() && pPub->hasStage(), "Expected staged manifest for failed-sibling 87");
                    const auto pubBackup = pPub->originalBackupPath();
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer->recordRatingJournal(writer->aliveToken(), pStage->claim(), pPub->manifest(), std::move(reply)));
                    }));
                    require(pPub->publish() == scanner::RatingFilePublication::State::Published,
                        "Could not publish failed-sibling 87 fixture");
                    fsPubBackupRel = QDir(fsRoot).relativeFilePath(QFile::decodeName(pubBackup.c_str())).toStdString();
                    fsPubDigest = digest(fsPub);
                    fsPubBackupDigest = digest(QFile::decodeName(pubBackup.c_str()));

                    // Expose original root A again (keeping A's exact inode) with only album/README.txt.
                    require(QFile::remove(fsRootA + u"/sibling.flac"_s) && QDir().mkpath(fsRootA + u"/album"_s),
                        "Could not prepare root A placeholder contents");
                    QFile readme(fsRootA + u"/album/README.txt"_s);
                    require(readme.open(QIODevice::WriteOnly) && readme.write("offline root A placeholder") > 0,
                        "Could not write album/README.txt on root A");
                    require(QDir().rename(fsRoot, fsRootB) && QDir().rename(fsRootA, fsRoot),
                        "Could not swap root B out and expose root A");

                    const auto directM = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), fsMatchIntent, fsMatchAttempt,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), false));
                    });
                    const auto directP = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), fsPubIntent, fsPubAttempt,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), true));
                    });
                    require(!directM && directM.error().code == d::CoreErrorCode::StaleRevision
                        && !directP && directP.error().code == d::CoreErrorCode::StaleRevision,
                        "Failed sibling capture falsely allowed direct ExternalConflict on offline root A");
                }
                const auto fsAwayBackup = QDir(fsRootB).filePath(QString::fromStdString(fsPubBackupRel));
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    waitRatingIdle(runtime);
                    const auto mRow = queryIntent(fsMatchIntent);
                    const auto pRow = queryIntent(fsPubIntent);
                    require(mRow.size() == 1 && mRow[0][0] == std::string("0") && mRow[0][1] == std::string("0")
                        && pRow.size() == 1 && pRow[0][0] == std::string("0") && pRow[0][1] == std::string("0"),
                        "Worker recovery finalized ExternalConflict via failed sibling capture on offline root A");
                    require(QFileInfo::exists(fsAwayBackup) && digest(fsAwayBackup) == fsPubBackupDigest,
                        "Deferred failed-sibling recovery disturbed side/original");
                    runtime.stop();
                }
                // Even without ops_binding_root, the sibling fallback must exclude failed sibling captures.
                execCoreSql(
                    "DELETE FROM ops_binding_root WHERE root=(SELECT root FROM ops_file_root WHERE absolute_path=?1)",
                    {fsRoot.toStdString()});
                {
                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    const auto fallbackM = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), fsMatchIntent, fsMatchAttempt,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), false));
                    });
                    const auto fallbackP = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), fsPubIntent, fsPubAttempt,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), true));
                    });
                    require(!fallbackM && fallbackM.error().code == d::CoreErrorCode::StaleRevision
                        && !fallbackP && fallbackP.error().code == d::CoreErrorCode::StaleRevision,
                        "Sibling fallback without ops_binding_root admitted failed sibling capture from root A");
                }
                // Restore root B and rescan: both journals must settle cleanly with side/original retired.
                require(QDir(fsRoot).removeRecursively() && QDir().rename(fsRootB, fsRoot),
                    "Could not restore failed-sibling root B");
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    runtime.scan(fsRoot);
                    require(QTest::qWaitFor([&] {
                        const auto mRow = queryIntent(fsMatchIntent);
                        const auto pRow = queryIntent(fsPubIntent);
                        return mRow.size() == 1 && mRow[0][0] == std::string("11") && mRow[0][1] == std::string("1")
                            && pRow.size() == 1 && pRow[0][0] == std::string("12") && pRow[0][1] == std::string("1");
                    }, 10000), "Restored failed-sibling root B did not settle Matching and Published");
                    waitRatingIdle(runtime);
                    require(QDir(fsRoot + u"/album"_s).entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                        "Restored failed-sibling root B did not retire side/original");
                    require(digest(fsMatch) == fsMatchDigest && digest(fsPub) == fsPubDigest,
                        "Restored failed-sibling root B altered file digests");
                    runtime.stop();
                }
                QDir(fsRoot).removeRecursively();
            }

            // A file exceeding the 32 MiB local-binding content budget must still record its scan
            // root identity independently of whole-file hashing, and even when expected root
            // identity is absent after an incomplete scan, a same-device nested placeholder must
            // defer rather than finalizing ExternalConflict.
            {
                const auto largeRoot = area + u"/large-overbudget-root"_s;
                const auto largeAway = area + u"/large-overbudget-away"_s;
                const auto largeAlbum = largeRoot + u"/album"_s;
                const auto largeUnreadable = largeRoot + u"/unreadable"_s;
                const auto cleanLarge = qScopeGuard([&] {
                    chmod(QFile::encodeName(largeUnreadable).constData(), 0755);
                    chmod(QFile::encodeName(largeAway + u"/unreadable"_s).constData(), 0755);
                    QDir(largeRoot).removeRecursively();
                    QDir(largeAway).removeRecursively();
                });
                require(QDir().mkpath(largeAlbum), "Could not create large-FLAC root");
                const auto largeMatch = makeRated(largeAlbum, u"large-match.flac"_s, "Large Match", "1");
                const auto largePub = makeRated(largeAlbum, u"large-pub.flac"_s, "Large Pub", "2");
                constexpr qint64 largeBytes = 35138700;
                for (const auto &largePath : {largeMatch, largePub}) {
                    QFile f(largePath);
                    require(f.open(QIODevice::ReadWrite) && f.resize(largeBytes),
                        "Could not resize large FLAC fixture past 32 MiB budget");
                }
                struct stat largeRootStat {};
                require(lstat(QFile::encodeName(largeRoot).constData(), &largeRootStat) == 0,
                    "Could not stat large-FLAC root");
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.scan(largeRoot);
                    runtime.stop();
                }
                const auto largeProofRows = coreSql(profile, generation,
                    "SELECT w.whole, w.root_device, w.root_inode FROM ops_binding_content w "
                    "JOIN ops_file_capture c ON c.file_rid=w.file_rid AND c.version=w.version "
                    "JOIN ops_file_placement p ON p.file_rid=w.file_rid "
                    "JOIN ops_file_root r ON r.root=p.root WHERE r.absolute_path=?1",
                    {largeRoot.toStdString()});
                require(largeProofRows.size() == 2 && std::ranges::all_of(largeProofRows, [&](const auto &row) {
                    return !row[0].has_value()
                        && row[1] == std::to_string(largeRootStat.st_dev)
                        && row[2] == std::to_string(largeRootStat.st_ino);
                }), "Over-budget >32 MiB FLAC capture did not record root identity independently of content digest");

                // Run a forced scan with one unrelated unreadable subdirectory so succeeded=0,
                // ops_binding_root is removed, and ops_file_root_unavailable remains empty.
                require(QDir().mkpath(largeUnreadable)
                    && chmod(QFile::encodeName(largeUnreadable).constData(), 0000) == 0,
                    "Could not create unreadable subdirectory under large-FLAC root");
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.scan(largeRoot, true);
                    runtime.stop();
                }
                const auto largeScanRows = coreSql(profile, generation,
                    "SELECT sr.succeeded, "
                    "EXISTS(SELECT 1 FROM ops_binding_root br WHERE br.root=r.root), "
                    "EXISTS(SELECT 1 FROM ops_file_root_unavailable u WHERE u.root=r.root) "
                    "FROM ops_file_root r JOIN ops_file_scan_result sr ON sr.root=r.root "
                    "WHERE r.absolute_path=?1", {largeRoot.toStdString()});
                require(largeScanRows.size() == 1 && largeScanRows[0][0] == std::string("0")
                    && largeScanRows[0][1] == std::string("0") && largeScanRows[0][2] == std::string("0"),
                    "Incomplete forced scan did not clear ops_binding_root with zero unavailable markers");

                const auto largeMatchDigest = digest(largeMatch);
                std::int64_t largeMatchIntent = 0, largePubIntent = 0;
                std::string largeMatchAttempt, largePubAttempt, largePubBackupRel;
                QByteArray largePubDigest, largePubBackupDigest;
                {
                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    const auto mOut = take(submit<d::CoreCommandOutcome>(*writer,
                        ratingCommand(corePath, largeMatch, id("edit"), 85)));
                    largeMatchIntent = mOut.ratingTargets.front().id;
                    largeMatchAttempt = id("edit");
                    take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{largeMatchAttempt,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, largeMatchIntent, {}}, {}}));
                    auto mStage = scanner::prepareCoreRatingMirror(corePath, largeMatchIntent, largeMatchAttempt, stageRoot.toStdString());
                    require(mStage.has_value(), "Could not prepare large-FLAC 85 mirror");
                    auto mPub = scanner::RatingFilePublication::prepare(*mStage);
                    require(mPub.has_value() && !mPub->hasStage(), "Expected no-op manifest for large-FLAC 85");
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer->recordRatingJournal(writer->aliveToken(), mStage->claim(), mPub->manifest(), std::move(reply)));
                    }));

                    const auto pOut = take(submit<d::CoreCommandOutcome>(*writer,
                        ratingCommand(corePath, largePub, id("edit"), 87)));
                    largePubIntent = pOut.ratingTargets.front().id;
                    largePubAttempt = id("edit");
                    take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{largePubAttempt,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, largePubIntent, {}}, {}}));
                    auto pStage = scanner::prepareCoreRatingMirror(corePath, largePubIntent, largePubAttempt, stageRoot.toStdString());
                    require(pStage.has_value(), "Could not prepare large-FLAC 87 mirror");
                    auto pPub = scanner::RatingFilePublication::prepare(*pStage);
                    require(pPub.has_value() && pPub->hasStage(), "Expected staged manifest for large-FLAC 87");
                    const auto pubBackup = pPub->originalBackupPath();
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer->recordRatingJournal(writer->aliveToken(), pStage->claim(), pPub->manifest(), std::move(reply)));
                    }));
                    require(pPub->publish() == scanner::RatingFilePublication::State::Published,
                        "Could not publish large-FLAC 87 fixture");
                    largePubBackupRel = QDir(largeRoot).relativeFilePath(QFile::decodeName(pubBackup.c_str())).toStdString();
                    largePubDigest = digest(largePub);
                    largePubBackupDigest = digest(QFile::decodeName(pubBackup.c_str()));

                    // Substitute a same-device directory containing only album/README.txt.
                    require(QDir().rename(largeRoot, largeAway) && QDir().mkpath(largeAlbum),
                        "Could not swap large-FLAC root with same-device stub");
                    QFile readme(largeAlbum + u"/README.txt"_s);
                    require(readme.open(QIODevice::WriteOnly) && readme.write("same-device stub") > 0,
                        "Could not write large-FLAC album/README.txt stub");

                    const auto directM = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), largeMatchIntent, largeMatchAttempt,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), false));
                    });
                    const auto directP = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), largePubIntent, largePubAttempt,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), true));
                    });
                    require(!directM && directM.error().code == d::CoreErrorCode::StaleRevision
                        && !directP && directP.error().code == d::CoreErrorCode::StaleRevision,
                        "Large-FLAC direct settlement did not defer on same-device album/README.txt stub");
                }
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    waitRatingIdle(runtime);
                    const auto mRow = queryIntent(largeMatchIntent);
                    const auto pRow = queryIntent(largePubIntent);
                    require(mRow.size() == 1 && mRow[0][0] == std::string("0") && mRow[0][1] == std::string("0")
                        && pRow.size() == 1 && pRow[0][0] == std::string("0") && pRow[0][1] == std::string("0"),
                        "Large-FLAC worker recovery settled ExternalConflict instead of deferring");
                    runtime.stop();
                }

                // Also verify the missing-root-identity defense layer directly when a legacy row has
                // NULL root_device/root_inode and no ops_binding_root entry.
                execCoreSql(
                    "UPDATE ops_binding_content SET root_device=NULL, root_inode=NULL "
                    "WHERE file_rid IN (SELECT p.file_rid FROM ops_file_placement p "
                    "JOIN ops_file_root r ON r.root=p.root WHERE r.absolute_path=?1)",
                    {largeRoot.toStdString()});
                {
                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    const auto legacyM = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), largeMatchIntent, largeMatchAttempt,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), false));
                    });
                    const auto legacyP = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), largePubIntent, largePubAttempt,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), true));
                    });
                    require(!legacyM && legacyM.error().code == d::CoreErrorCode::StaleRevision
                        && !legacyP && legacyP.error().code == d::CoreErrorCode::StaleRevision,
                        "Missing-root-identity direct settlement took same-device fast path on nested stub");
                }
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    waitRatingIdle(runtime);
                    const auto mRow = queryIntent(largeMatchIntent);
                    const auto pRow = queryIntent(largePubIntent);
                    require(mRow.size() == 1 && mRow[0][0] == std::string("0") && mRow[0][1] == std::string("0")
                        && pRow.size() == 1 && pRow[0][0] == std::string("0") && pRow[0][1] == std::string("0"),
                        "Missing-root-identity worker recovery settled ExternalConflict on nested stub");
                    runtime.stop();
                }

                // Direct RatingPublicationProof::scanRootReachable checks for absent expected root identity.
                {
                    struct stat stubAlbumStat {}, awayAlbumStat {};
                    require(lstat(QFile::encodeName(largeAlbum).constData(), &stubAlbumStat) == 0
                        && lstat(QFile::encodeName(largeAway + u"/album"_s).constData(), &awayAlbumStat) == 0,
                        "Could not stat albums for direct scanRootReachable check");
                    d::RatingPublicationProof probe;
                    probe.sourcePath = largeMatch.toStdString();
                    probe.parentDevice = static_cast<std::uint64_t>(awayAlbumStat.st_dev);
                    probe.parentInode = static_cast<std::uint64_t>(awayAlbumStat.st_ino);
                    require(!probe.scanRootReachable(largeRoot.toStdString(), {}, {}, {}),
                        "scanRootReachable accepted bare same-device match for nested path without root identity");
                    // With a synthetic differing parentDevice below an unchanged root identity,
                    // scanRootReachable must reject an unmounted mountpoint on the root device.
                    probe.parentDevice = static_cast<std::uint64_t>(stubAlbumStat.st_dev) + 1;
                    struct stat stubRootStat {};
                    require(lstat(QFile::encodeName(largeRoot).constData(), &stubRootStat) == 0,
                        "Could not stat stub root for nested-device unit check");
                    require(!probe.scanRootReachable(largeRoot.toStdString(),
                        std::to_string(stubRootStat.st_dev), std::to_string(stubRootStat.st_ino), {}),
                        "scanRootReachable bypassed nested parent device beneath an unchanged scan root");
                }

                // Restore intact large root (still with NULL root_device/root_inode on the legacy rows)
                // and verify both journals settle cleanly and retire side/original.
                require(chmod(QFile::encodeName(largeAway + u"/unreadable"_s).constData(), 0755) == 0
                    && QDir(largeAway + u"/unreadable"_s).removeRecursively()
                    && QDir(largeRoot).removeRecursively() && QDir().rename(largeAway, largeRoot),
                    "Could not restore large-FLAC root");
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    runtime.scan(largeRoot);
                    require(QTest::qWaitFor([&] {
                        const auto mRow = queryIntent(largeMatchIntent);
                        const auto pRow = queryIntent(largePubIntent);
                        return mRow.size() == 1 && mRow[0][0] == std::string("11") && mRow[0][1] == std::string("1")
                            && pRow.size() == 1 && pRow[0][0] == std::string("12") && pRow[0][1] == std::string("1");
                    }, 10000), "Restored large-FLAC root did not settle Matching and Published");
                    waitRatingIdle(runtime);
                    require(QDir(largeAlbum).entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                        "Restored large-FLAC Published journal did not retire side/original");
                    require(digest(largeMatch) == largeMatchDigest && digest(largePub) == largePubDigest,
                        "Restored large-FLAC recovery altered file digests");
                    runtime.stop();
                }
            }

            // Unmounting a nested filesystem below an unchanged scan root must defer intact rating
            // journals while preserving ordinary file and subdirectory deletion conflicts on the
            // still-mounted nested volume.
            {
                const auto nestedMountArea = area + u"/nested-mount-subproc"_s;
                require(QDir().mkpath(nestedMountArea), "Could not create nested-mount regression scratch directory");
                QProcess unshareProc;
                unshareProc.start(u"unshare"_s, {u"-Ur"_s, u"-m"_s,
                    QCoreApplication::applicationFilePath(), u"--nested-mount-regression"_s, nestedMountArea});
                require(unshareProc.waitForFinished(60000),
                    "Nested mount regression child process timed out");
                require(unshareProc.exitStatus() == QProcess::NormalExit && unshareProc.exitCode() == 0,
                    "Nested mount regression failed: "
                        + unshareProc.readAllStandardError().toStdString()
                        + unshareProc.readAllStandardOutput().toStdString());
                QDir(nestedMountArea).removeRecursively();
            }

            // A stale placement retry paused at filePlacementsReady must bind its observations to
            // the walk's enumerated root identity and abort without publishing placement losses or
            // an available walk receipt if the root directory is replaced before commit.
            {
                const auto stageRacePublished = [&](d::DomainCoordinator &writer, const QString &rootDir,
                    const QString &filePath, std::string &attemptOut,
                    std::shared_ptr<const d::RatingPublicationRead> &readOut,
                    std::unique_ptr<scanner::RatingFilePublication> &pubOut) -> std::int64_t {
                    const auto outcome = take(submit<d::CoreCommandOutcome>(writer,
                        ratingCommand(corePath, filePath, id("edit"), 87)));
                    const auto intentId = outcome.ratingTargets.front().id;
                    attemptOut = id("edit");
                    take(submit<d::CoreCommandOutcome>(writer, d::CoreCommand{attemptOut,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                    auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptOut, stageRoot.toStdString());
                    require(stage.has_value(), "Could not prepare placement-retry mirror");
                    auto pub = scanner::RatingFilePublication::prepare(*stage);
                    require(pub.has_value() && pub->hasStage(), "Expected staged manifest for placement-retry test");
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer.recordRatingJournal(writer.aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                    }));
                    require(pub->publish() == scanner::RatingFilePublication::State::Published,
                        "Could not publish placement-retry fixture");
                    Track publishedTrack;
                    MetadataBlob::FullMetadata publishedMeta;
                    const auto observed = TagReader().readObserved(pub->path(), pub->preparedFile().signature,
                        publishedTrack, publishedMeta);
                    require(observed.has_value(), "Could not read published placement-retry file");
                    const auto encoded = MetadataBlob::encode(publishedMeta);
                    publishedTrack.fullMetadataBlob = encoded.data;
                    publishedTrack.fullMetadataRawSize = encoded.rawSize;
                    const auto proofContent = d::binding::FileContentProof::readVerified(
                        rootDir.toStdString(), "track.flac", *observed, publishedTrack,
                        rawToHex(pub->outputDigest()));
                    require(proofContent != nullptr, "Could not build content proof for placement-retry test");
                    readOut = std::make_shared<d::RatingPublicationRead>(
                        d::RatingPublicationRead{*observed, muzaiten::scanner::fileTagCaptureFromTrack(publishedTrack),
                            proofContent});
                    pubOut = std::make_unique<scanner::RatingFilePublication>(std::move(*pub));
                    return intentId;
                };

                // Case A: Swap root away to an empty replacement directory while paused at filePlacementsReady.
                const auto swapRoot = area + u"/retry-swap-root"_s;
                const auto swapAway = area + u"/retry-swap-away"_s;
                require(QDir().mkpath(swapRoot), "Could not create retry-swap root");
                const auto swapTrack = makeRated(swapRoot, u"track.flac"_s, "Retry Swap Track", "1");
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.scan(swapRoot);
                    runtime.stop();
                }
                struct stat swapOrigStat {};
                require(lstat(QFile::encodeName(swapRoot).constData(), &swapOrigStat) == 0,
                    "Could not stat retry-swap original root");
                QByteArray swapPublishedDigest;
                {
                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    std::string swapAttempt;
                    std::shared_ptr<const d::RatingPublicationRead> swapRead;
                    std::unique_ptr<scanner::RatingFilePublication> swapPub;
                    const auto swapIntent = stageRacePublished(*writer, swapRoot, swapTrack,
                        swapAttempt, swapRead, swapPub);
                    swapPublishedDigest = digest(swapTrack);

                    const auto swapErr = runDirectCoreScan(*writer, swapRoot, true, {}, [&] {
                        const auto settled = take(await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                            take(writer->settleRatingPublication(writer->aliveToken(), swapIntent, swapAttempt,
                                d::RatingIntentState::Published, true, swapRead, std::move(reply), true));
                        }));
                        require(settled.disposition == d::RatingIntentState::Published,
                            "Could not settle concurrent 87 publication before root swap");
                        require(swapPub->retireOriginal(), "Could not retire retry-swap original");
                        take(await<d::CoreResult<void>>([&](auto reply) {
                            take(writer->finishRatingRetirement(writer->aliveToken(), swapIntent, swapAttempt, std::move(reply)));
                        }));
                        require(QDir().rename(swapRoot, swapAway) && QDir().mkdir(swapRoot),
                            "Could not swap root to empty replacement directory at filePlacementsReady");
                    });
                    require(!swapErr.isEmpty(),
                        "Scan succeeded despite root replacement while paused at filePlacementsReady");

                    const auto placementRow = coreSql(profile, generation,
                        "SELECT p.version, p.present FROM ops_file_placement p "
                        "JOIN ops_file_root r ON r.root=p.root WHERE r.absolute_path=?1 AND p.relative_path='track.flac'",
                        {swapRoot.toStdString()});
                    require(placementRow.size() == 1 && placementRow[0][0] == std::string("4")
                        && placementRow[0][1] == std::string("1"),
                        "Stale placement retry marked intact track missing after root replacement");
                    const auto walkRows = coreSql(profile, generation,
                        "SELECT sr.succeeded, EXISTS(SELECT 1 FROM ops_binding_root br WHERE br.root=r.root) "
                        "FROM ops_file_root r JOIN ops_file_scan_result sr ON sr.root=r.root "
                        "WHERE r.absolute_path=?1", {swapRoot.toStdString()});
                    require(walkRows.size() == 1 && walkRows[0][0] == std::string("0")
                        && walkRows[0][1] == std::string("0"),
                        "Replaced root scan recorded succeeded=1 or retained stale ops_binding_root");
                }
                require(QDir(swapRoot).removeRecursively() && QDir().rename(swapAway, swapRoot),
                    "Could not restore retry-swap original root");
                require(digest(swapTrack) == swapPublishedDigest,
                    "Restored retry-swap root lost intact published file");
                QDir(swapRoot).removeRecursively();

                // Case B: Identical pause at filePlacementsReady with the original root directory retained.
                const auto keepRoot = area + u"/retry-keep-root"_s;
                require(QDir().mkpath(keepRoot), "Could not create retry-keep root");
                const auto keepTrack = makeRated(keepRoot, u"track.flac"_s, "Retry Keep Track", "1");
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.scan(keepRoot);
                    runtime.stop();
                }
                struct stat keepOrigStat {};
                require(lstat(QFile::encodeName(keepRoot).constData(), &keepOrigStat) == 0,
                    "Could not stat retry-keep original root");
                {
                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    std::string keepAttempt;
                    std::shared_ptr<const d::RatingPublicationRead> keepRead;
                    std::unique_ptr<scanner::RatingFilePublication> keepPub;
                    const auto keepIntent = stageRacePublished(*writer, keepRoot, keepTrack,
                        keepAttempt, keepRead, keepPub);

                    const auto keepErr = runDirectCoreScan(*writer, keepRoot, true, {}, [&] {
                        const auto settled = take(await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                            take(writer->settleRatingPublication(writer->aliveToken(), keepIntent, keepAttempt,
                                d::RatingIntentState::Published, true, keepRead, std::move(reply), true));
                        }));
                        require(settled.disposition == d::RatingIntentState::Published,
                            "Could not settle concurrent 87 publication on retained root");
                        require(keepPub->retireOriginal(), "Could not retire retry-keep original");
                        take(await<d::CoreResult<void>>([&](auto reply) {
                            take(writer->finishRatingRetirement(writer->aliveToken(), keepIntent, keepAttempt, std::move(reply)));
                        }));
                    });
                    require(keepErr.isEmpty(),
                        "Retained-root stale placement retry failed: " + keepErr.toStdString());
                    const auto placementRow = coreSql(profile, generation,
                        "SELECT p.version, p.present FROM ops_file_placement p "
                        "JOIN ops_file_root r ON r.root=p.root WHERE r.absolute_path=?1 AND p.relative_path='track.flac'",
                        {keepRoot.toStdString()});
                    require(placementRow.size() == 1 && placementRow[0][0] == std::string("6")
                        && placementRow[0][1] == std::string("1"),
                        "Retained-root stale placement retry did not finish at version 6, present=1");
                    const auto walkRows = coreSql(profile, generation,
                        "SELECT sr.succeeded, br.inode FROM ops_file_root r "
                        "JOIN ops_file_scan_result sr ON sr.root=r.root "
                        "JOIN ops_binding_root br ON br.root=r.root WHERE r.absolute_path=?1",
                        {keepRoot.toStdString()});
                    require(walkRows.size() == 1 && walkRows[0][0] == std::string("1")
                        && walkRows[0][1] == std::to_string(keepOrigStat.st_ino),
                        "Retained-root stale placement retry did not record available walk for original root inode");
                }
                QDir(keepRoot).removeRecursively();

                // Case C: Root replacement between UpdateFilePlacements submission and Core owner
                // execution must roll back sightings, losses, mid-transaction swaps, and retries.
                const auto clearPlacementHooks = qScopeGuard([&] {
                    std::lock_guard lock(placementHookMutex);
                    onPlacementRootSelect = {};
                    onPlacementRowWrite = {};
                    placementRootSelectSkip = 0;
                    placementRowWriteSkip = 0;
                });

                // Subcase C1: Restore root B right before Core owner executes the second
                // UpdateFilePlacements batch (missing-file loss for track.flac).
                {
                    const auto lossRoot = area + u"/queued-loss-root"_s;
                    const auto lossAwayB = area + u"/queued-loss-away-b"_s;
                    const auto lossAwayA = area + u"/queued-loss-away-a"_s;
                    const auto cleanLoss = qScopeGuard([&] {
                        QDir(lossRoot).removeRecursively();
                        QDir(lossAwayB).removeRecursively();
                        QDir(lossAwayA).removeRecursively();
                    });
                    require(QDir().mkpath(lossRoot), "Could not create queued-loss root B");
                    const auto trackB = makeRated(lossRoot, u"track.flac"_s, "Queued Loss Original", "1");
                    {
                        ScanRuntime runtime(profile, generation);
                        runtime.scan(lossRoot);
                        runtime.stop();
                    }
                    const auto preRow = coreSql(profile, generation,
                        "SELECT p.version, p.present FROM ops_file_placement p "
                        "JOIN ops_file_root r ON r.root=p.root WHERE r.absolute_path=?1 AND p.relative_path='track.flac'",
                        {lossRoot.toStdString()});
                    require(preRow.size() == 1 && preRow[0][0] == std::string("2") && preRow[0][1] == std::string("1"),
                        "Expected queued-loss track.flac at version 2, present 1 before forced scan");
                    const auto trackBDigest = digest(trackB);

                    require(QDir().rename(lossRoot, lossAwayB) && QDir().mkpath(lossRoot),
                        "Could not swap root B aside for directory A");
                    makeRated(lossRoot, u"other.flac"_s, "Queued Loss Directory A", "2");

                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    bool swapped = false;
                    {
                        std::lock_guard lock(placementHookMutex);
                        // Skip batch 1's entry select and beforeCommit select so we fire on batch 2 entry (loss batch).
                        placementRootSelectSkip = 2;
                        onPlacementRootSelect = [&] {
                            require(QDir().rename(lossRoot, lossAwayA) && QDir().rename(lossAwayB, lossRoot),
                                "Could not restore root B before loss batch execution");
                            swapped = true;
                        };
                    }
                    const auto scanErr = runDirectCoreScan(*writer, lossRoot, true);
                    require(swapped && scanErr == u"Source directory changed during enumeration"_s,
                        "Queued loss batch did not abort when root B was restored before owner execution: "
                            + scanErr.toStdString());

                    const auto postRow = coreSql(profile, generation,
                        "SELECT p.version, p.present FROM ops_file_placement p "
                        "JOIN ops_file_root r ON r.root=p.root WHERE r.absolute_path=?1 AND p.relative_path='track.flac'",
                        {lossRoot.toStdString()});
                    require(postRow.size() == 1 && postRow[0][0] == std::string("2") && postRow[0][1] == std::string("1"),
                        "Queued loss batch committed disappearance after root B was restored");
                    const auto lossCount = coreSql(profile, generation,
                        "SELECT count(*) FROM ops_binding_loss l JOIN ops_file_placement p ON p.file_rid=l.file_rid "
                        "JOIN ops_file_root r ON r.root=p.root WHERE r.absolute_path=?1",
                        {lossRoot.toStdString()})[0][0];
                    require(lossCount == std::string("0"),
                        "Queued loss batch recorded ops_binding_loss after root B was restored");
                    const auto walkRow = coreSql(profile, generation,
                        "SELECT sr.succeeded, EXISTS(SELECT 1 FROM ops_binding_root br WHERE br.root=r.root) "
                        "FROM ops_file_root r JOIN ops_file_scan_result sr ON sr.root=r.root "
                        "WHERE r.absolute_path=?1", {lossRoot.toStdString()});
                    require(walkRow.size() == 1 && walkRow[0][0] == std::string("0") && walkRow[0][1] == std::string("0"),
                        "Queued loss swap scan recorded succeeded=1 or retained ops_binding_root");
                    require(digest(trackB) == trackBDigest, "Queued loss swap disturbed original track.flac");
                }

                // Subcase C2: Restore root B right before Core owner executes the first
                // UpdateFilePlacements batch (sighting of other.flac).
                {
                    const auto sightRoot = area + u"/queued-sighting-root"_s;
                    const auto sightAwayB = area + u"/queued-sighting-away-b"_s;
                    const auto sightAwayA = area + u"/queued-sighting-away-a"_s;
                    const auto cleanSight = qScopeGuard([&] {
                        QDir(sightRoot).removeRecursively();
                        QDir(sightAwayB).removeRecursively();
                        QDir(sightAwayA).removeRecursively();
                    });
                    require(QDir().mkpath(sightRoot), "Could not create queued-sighting root B");
                    const auto trackB = makeRated(sightRoot, u"track.flac"_s, "Queued Sighting Original", "1");
                    {
                        ScanRuntime runtime(profile, generation);
                        runtime.scan(sightRoot);
                        runtime.stop();
                    }
                    const auto trackBDigest = digest(trackB);
                    require(QDir().rename(sightRoot, sightAwayB) && QDir().mkpath(sightRoot),
                        "Could not swap sighting root B aside for directory A");
                    makeRated(sightRoot, u"other.flac"_s, "Queued Sighting Directory A", "2");

                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    bool swapped = false;
                    {
                        std::lock_guard lock(placementHookMutex);
                        placementRootSelectSkip = 0;
                        onPlacementRootSelect = [&] {
                            require(QDir().rename(sightRoot, sightAwayA) && QDir().rename(sightAwayB, sightRoot),
                                "Could not restore root B before sighting batch execution");
                            swapped = true;
                        };
                    }
                    const auto scanErr = runDirectCoreScan(*writer, sightRoot, true);
                    require(swapped && scanErr == u"Source directory changed during enumeration"_s,
                        "Queued sighting batch did not abort when root B was restored before owner execution: "
                            + scanErr.toStdString());

                    const auto phantomCount = coreSql(profile, generation,
                        "SELECT count(*) FROM ops_file_placement p JOIN ops_file_root r ON r.root=p.root "
                        "WHERE r.absolute_path=?1 AND p.relative_path='other.flac'",
                        {sightRoot.toStdString()})[0][0];
                    require(phantomCount == std::string("0"),
                        "Queued sighting batch admitted phantom other.flac after root B was restored");
                    const auto trackRow = coreSql(profile, generation,
                        "SELECT p.version, p.present FROM ops_file_placement p JOIN ops_file_root r ON r.root=p.root "
                        "WHERE r.absolute_path=?1 AND p.relative_path='track.flac'",
                        {sightRoot.toStdString()});
                    require(trackRow.size() == 1 && trackRow[0][0] == std::string("2") && trackRow[0][1] == std::string("1"),
                        "Queued sighting abort altered intact track.flac placement");
                    require(digest(trackB) == trackBDigest, "Queued sighting abort disturbed track.flac");
                }

                // Subcase C3: Restore root B mid-transaction after UPDATE ops_file_placement and
                // before beforeCommit so the durable boundary rolls back the placement loss.
                {
                    const auto midRoot = area + u"/queued-midtx-root"_s;
                    const auto midAwayB = area + u"/queued-midtx-away-b"_s;
                    const auto midAwayA = area + u"/queued-midtx-away-a"_s;
                    const auto cleanMid = qScopeGuard([&] {
                        QDir(midRoot).removeRecursively();
                        QDir(midAwayB).removeRecursively();
                        QDir(midAwayA).removeRecursively();
                    });
                    require(QDir().mkpath(midRoot), "Could not create mid-transaction root B");
                    const auto trackB = makeRated(midRoot, u"track.flac"_s, "MidTx Original", "1");
                    {
                        ScanRuntime runtime(profile, generation);
                        runtime.scan(midRoot);
                        runtime.stop();
                    }
                    require(QDir().rename(midRoot, midAwayB) && QDir().mkpath(midRoot),
                        "Could not swap mid-tx root B aside for directory A");
                    makeRated(midRoot, u"other.flac"_s, "MidTx Directory A", "2");

                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    bool swapped = false;
                    {
                        std::lock_guard lock(placementHookMutex);
                        // Skip batch 1's INSERT of other.flac so the hook fires on batch 2's UPDATE of track.flac.
                        placementRowWriteSkip = 1;
                        onPlacementRowWrite = [&] {
                            require(QDir().rename(midRoot, midAwayA) && QDir().rename(midAwayB, midRoot),
                                "Could not restore root B mid-transaction before commit");
                            swapped = true;
                        };
                    }
                    const auto scanErr = runDirectCoreScan(*writer, midRoot, true);
                    require(swapped && scanErr == u"Source directory changed during enumeration"_s,
                        "Mid-transaction root swap did not roll back at beforeCommit: " + scanErr.toStdString());
                    const auto postRow = coreSql(profile, generation,
                        "SELECT p.version, p.present FROM ops_file_placement p JOIN ops_file_root r ON r.root=p.root "
                        "WHERE r.absolute_path=?1 AND p.relative_path='track.flac'",
                        {midRoot.toStdString()});
                    require(postRow.size() == 1 && postRow[0][0] == std::string("2") && postRow[0][1] == std::string("1"),
                        "Mid-transaction root swap committed placement loss instead of rolling back");
                    const auto lossCount = coreSql(profile, generation,
                        "SELECT count(*) FROM ops_binding_loss l JOIN ops_file_placement p ON p.file_rid=l.file_rid "
                        "JOIN ops_file_root r ON r.root=p.root WHERE r.absolute_path=?1",
                        {midRoot.toStdString()})[0][0];
                    require(lossCount == std::string("0"),
                        "Mid-transaction root swap leaked ops_binding_loss after rollback");
                }

                // Subcase C4: Swap root between a StaleRevision retry submission and Core owner
                // execution; the retry must be rejected and rolled back cleanly.
                {
                    const auto retrySwapRoot = area + u"/queued-retry-swap-root"_s;
                    const auto retrySwapAway = area + u"/queued-retry-swap-away"_s;
                    const auto cleanRetrySwap = qScopeGuard([&] {
                        QDir(retrySwapRoot).removeRecursively();
                        QDir(retrySwapAway).removeRecursively();
                    });
                    require(QDir().mkpath(retrySwapRoot), "Could not create queued-retry-swap root");
                    const auto retryTrack = makeRated(retrySwapRoot, u"track.flac"_s, "Queued Retry Swap", "1");
                    {
                        ScanRuntime runtime(profile, generation);
                        runtime.scan(retrySwapRoot);
                        runtime.stop();
                    }
                    QByteArray publishedDigest;
                    {
                        auto writer = open(path, d::DomainOpen::ExistingPair);
                        std::string retryAttempt;
                        std::shared_ptr<const d::RatingPublicationRead> retryRead;
                        std::unique_ptr<scanner::RatingFilePublication> retryPub;
                        const auto retryIntent = stageRacePublished(*writer, retrySwapRoot, retryTrack,
                            retryAttempt, retryRead, retryPub);
                        publishedDigest = digest(retryTrack);

                        bool swappedBeforeRetry = false;
                        {
                            std::lock_guard lock(placementHookMutex);
                            // Initial batch runs 1 select and fails on version mismatch before beforeCommit;
                            // fire on the 2nd select (entry of the StaleRevision retry submission).
                            placementRootSelectSkip = 1;
                            onPlacementRootSelect = [&] {
                                require(QDir().rename(retrySwapRoot, retrySwapAway) && QDir().mkdir(retrySwapRoot),
                                    "Could not replace root before StaleRevision retry execution");
                                swappedBeforeRetry = true;
                            };
                        }
                        const auto retryErr = runDirectCoreScan(*writer, retrySwapRoot, true, {}, [&] {
                            const auto settled = take(await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                                take(writer->settleRatingPublication(writer->aliveToken(), retryIntent, retryAttempt,
                                    d::RatingIntentState::Published, true, retryRead, std::move(reply), true));
                            }));
                            require(settled.disposition == d::RatingIntentState::Published,
                                "Could not settle concurrent 87 publication before queued retry swap");
                            require(retryPub->retireOriginal(), "Could not retire queued-retry-swap original");
                            take(await<d::CoreResult<void>>([&](auto reply) {
                                take(writer->finishRatingRetirement(writer->aliveToken(), retryIntent, retryAttempt, std::move(reply)));
                            }));
                        });
                        require(swappedBeforeRetry && retryErr == u"Source directory changed during enumeration"_s,
                            "Queued StaleRevision retry did not reject root replacement at Core owner: "
                                + retryErr.toStdString());
                        const auto placementRow = coreSql(profile, generation,
                            "SELECT p.version, p.present FROM ops_file_placement p "
                            "JOIN ops_file_root r ON r.root=p.root WHERE r.absolute_path=?1 AND p.relative_path='track.flac'",
                            {retrySwapRoot.toStdString()});
                        require(placementRow.size() == 1 && placementRow[0][0] == std::string("4")
                            && placementRow[0][1] == std::string("1"),
                            "Queued StaleRevision retry modified placement after root replacement");
                        const auto walkRow = coreSql(profile, generation,
                            "SELECT sr.succeeded, EXISTS(SELECT 1 FROM ops_binding_root br WHERE br.root=r.root) "
                            "FROM ops_file_root r JOIN ops_file_scan_result sr ON sr.root=r.root "
                            "WHERE r.absolute_path=?1", {retrySwapRoot.toStdString()});
                        require(walkRow.size() == 1 && walkRow[0][0] == std::string("0")
                            && walkRow[0][1] == std::string("0"),
                            "Queued StaleRevision retry recorded succeeded=1 or retained ops_binding_root");
                    }
                    require(QDir(retrySwapRoot).removeRecursively() && QDir().rename(retrySwapAway, retrySwapRoot),
                        "Could not restore queued-retry-swap original root");
                    require(digest(retryTrack) == publishedDigest,
                        "Restored queued-retry-swap root lost intact published file");
                }
            }

            // An unscanned substitute root containing only a 0-byte or corrupt non-audio file with
            // an audio suffix must never confirm reachability or finalize ExternalConflict, while
            // restoring the original root settles both 85 and 87 cleanly.
            {
                const auto stubRoot = area + u"/unreadable-audio-stub-root"_s;
                const auto stubAway = area + u"/unreadable-audio-stub-away"_s;
                const auto stubAlbum = stubRoot + u"/album"_s;
                const auto cleanStub = qScopeGuard([&] {
                    QDir(stubRoot).removeRecursively();
                    QDir(stubAway).removeRecursively();
                });
                require(QDir().mkpath(stubAlbum), "Could not create unreadable-audio-stub root");
                const auto stubMatch = makeRated(stubAlbum, u"rated-match.flac"_s, "Stub Audio Match", "1");
                const auto stubPub = makeRated(stubAlbum, u"rated-pub.flac"_s, "Stub Audio Pub", "2");
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.scan(stubRoot);
                    runtime.stop();
                }
                const auto stubMatchDigest = digest(stubMatch);
                std::int64_t stubMatchIntent = 0, stubPubIntent = 0;
                std::string stubMatchAttempt, stubPubAttempt, stubPubBackupRel;
                QByteArray stubPubDigest, stubPubBackupDigest;
                {
                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    const auto mOut = take(submit<d::CoreCommandOutcome>(*writer,
                        ratingCommand(corePath, stubMatch, id("edit"), 85)));
                    stubMatchIntent = mOut.ratingTargets.front().id;
                    stubMatchAttempt = id("edit");
                    take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{stubMatchAttempt,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, stubMatchIntent, {}}, {}}));
                    auto mStage = scanner::prepareCoreRatingMirror(corePath, stubMatchIntent, stubMatchAttempt, stageRoot.toStdString());
                    require(mStage.has_value(), "Could not prepare unreadable-audio-stub 85 mirror");
                    auto mPub = scanner::RatingFilePublication::prepare(*mStage);
                    require(mPub.has_value() && !mPub->hasStage(), "Expected no-op manifest for unreadable-audio-stub 85");
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer->recordRatingJournal(writer->aliveToken(), mStage->claim(), mPub->manifest(), std::move(reply)));
                    }));

                    const auto pOut = take(submit<d::CoreCommandOutcome>(*writer,
                        ratingCommand(corePath, stubPub, id("edit"), 87)));
                    stubPubIntent = pOut.ratingTargets.front().id;
                    stubPubAttempt = id("edit");
                    take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{stubPubAttempt,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, stubPubIntent, {}}, {}}));
                    auto pStage = scanner::prepareCoreRatingMirror(corePath, stubPubIntent, stubPubAttempt, stageRoot.toStdString());
                    require(pStage.has_value(), "Could not prepare unreadable-audio-stub 87 mirror");
                    auto pPub = scanner::RatingFilePublication::prepare(*pStage);
                    require(pPub.has_value() && pPub->hasStage(), "Expected staged manifest for unreadable-audio-stub 87");
                    const auto backupPath = pPub->originalBackupPath();
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer->recordRatingJournal(writer->aliveToken(), pStage->claim(), pPub->manifest(), std::move(reply)));
                    }));
                    require(pPub->publish() == scanner::RatingFilePublication::State::Published,
                        "Could not publish unreadable-audio-stub 87 fixture");
                    stubPubBackupRel = QDir(stubRoot).relativeFilePath(QFile::decodeName(backupPath.c_str())).toStdString();
                    stubPubDigest = digest(stubPub);
                    stubPubBackupDigest = digest(QFile::decodeName(backupPath.c_str()));

                    // Move original library aside and expose a new root with a 0-byte .flac file.
                    require(QDir().rename(stubRoot, stubAway) && QDir().mkpath(stubAlbum),
                        "Could not expose unscanned substitute root with new inodes");
                    {
                        QFile zeroFlac(stubAlbum + u"/unreadable-audio.flac"_s);
                        require(zeroFlac.open(QIODevice::WriteOnly | QIODevice::Truncate),
                            "Could not create 0-byte unreadable-audio.flac stub");
                    }

                    const auto directZeroM = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), stubMatchIntent, stubMatchAttempt,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), false));
                    });
                    const auto directZeroP = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), stubPubIntent, stubPubAttempt,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), true));
                    });
                    require(!directZeroM && directZeroM.error().code == d::CoreErrorCode::StaleRevision
                        && !directZeroP && directZeroP.error().code == d::CoreErrorCode::StaleRevision,
                        "Zero-byte .flac in unscanned substitute root allowed direct ExternalConflict");
                }
                const auto stubAwayBackup = QDir(stubAway).filePath(QString::fromStdString(stubPubBackupRel));
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    waitRatingIdle(runtime);
                    const auto mRow = queryIntent(stubMatchIntent);
                    const auto pRow = queryIntent(stubPubIntent);
                    require(mRow.size() == 1 && mRow[0][0] == std::string("0") && mRow[0][1] == std::string("0")
                        && pRow.size() == 1 && pRow[0][0] == std::string("0") && pRow[0][1] == std::string("0"),
                        "Zero-byte .flac in unscanned substitute root settled ExternalConflict during recovery");
                    require(QFileInfo::exists(stubAwayBackup) && digest(stubAwayBackup) == stubPubBackupDigest,
                        "Deferred 0-byte .flac recovery disturbed side/original");
                    runtime.stop();
                }

                // Replace the 0-byte stub with corrupt non-audio bytes and a truncated header stub.
                require(QFile::remove(stubAlbum + u"/unreadable-audio.flac"_s),
                    "Could not remove 0-byte .flac stub");
                {
                    QFile corruptFlac(stubAlbum + u"/corrupt-audio.flac"_s);
                    require(corruptFlac.open(QIODevice::WriteOnly | QIODevice::Truncate)
                        && corruptFlac.write("not valid flac audio payload at all") > 0,
                        "Could not write corrupt non-audio .flac stub");
                    QFile truncFlac(stubAlbum + u"/truncated-header.flac"_s);
                    require(truncFlac.open(QIODevice::WriteOnly | QIODevice::Truncate)
                        && truncFlac.write("fLaC", 4) == 4,
                        "Could not write truncated header .flac stub");
                }
                {
                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    const auto directCorruptM = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), stubMatchIntent, stubMatchAttempt,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), false));
                    });
                    const auto directCorruptP = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), stubPubIntent, stubPubAttempt,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), true));
                    });
                    require(!directCorruptM && directCorruptM.error().code == d::CoreErrorCode::StaleRevision
                        && !directCorruptP && directCorruptP.error().code == d::CoreErrorCode::StaleRevision,
                        "Corrupt non-audio .flac in unscanned substitute root allowed direct ExternalConflict");
                }
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    waitRatingIdle(runtime);
                    const auto mRow = queryIntent(stubMatchIntent);
                    const auto pRow = queryIntent(stubPubIntent);
                    require(mRow.size() == 1 && mRow[0][0] == std::string("0") && mRow[0][1] == std::string("0")
                        && pRow.size() == 1 && pRow[0][0] == std::string("0") && pRow[0][1] == std::string("0"),
                        "Corrupt non-audio .flac in unscanned substitute root settled ExternalConflict during recovery");
                    require(QFileInfo::exists(stubAwayBackup) && digest(stubAwayBackup) == stubPubBackupDigest,
                        "Deferred corrupt .flac recovery disturbed side/original");
                    runtime.stop();
                }

                // Zero-byte files placed at the exact original relative paths on an unscanned
                // replacement root (changed root and parent inodes) must not bypass audio checks.
                require(QFile::remove(stubAlbum + u"/corrupt-audio.flac"_s)
                    && QFile::remove(stubAlbum + u"/truncated-header.flac"_s),
                    "Could not remove corrupt .flac stubs");
                {
                    QFile zeroMatch(stubAlbum + u"/rated-match.flac"_s);
                    QFile zeroPub(stubAlbum + u"/rated-pub.flac"_s);
                    require(zeroMatch.open(QIODevice::WriteOnly | QIODevice::Truncate)
                        && zeroPub.open(QIODevice::WriteOnly | QIODevice::Truncate),
                        "Could not create 0-byte stubs at original relative paths");
                }
                {
                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    const auto directExactM = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), stubMatchIntent, stubMatchAttempt,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), false));
                    });
                    const auto directExactP = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), stubPubIntent, stubPubAttempt,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), true));
                    });
                    require(!directExactM && directExactM.error().code == d::CoreErrorCode::StaleRevision
                        && !directExactP && directExactP.error().code == d::CoreErrorCode::StaleRevision,
                        "Zero-byte files at original relative paths allowed direct ExternalConflict on unscanned substitute");
                }
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    waitRatingIdle(runtime);
                    const auto mRow = queryIntent(stubMatchIntent);
                    const auto pRow = queryIntent(stubPubIntent);
                    require(mRow.size() == 1 && mRow[0][0] == std::string("0") && mRow[0][1] == std::string("0")
                        && pRow.size() == 1 && pRow[0][0] == std::string("0") && pRow[0][1] == std::string("0"),
                        "Zero-byte files at original relative paths settled ExternalConflict on unscanned substitute");
                    require(QFileInfo::exists(stubAwayBackup) && digest(stubAwayBackup) == stubPubBackupDigest,
                        "Deferred exact-path 0-byte recovery disturbed side/original");
                    runtime.stop();
                }

                // Exact 42-byte FLAC header (fLaC + final STREAMINFO declaring 48 kHz stereo 250ms,
                // zero audio frames) must be rejected on an unscanned substitute root even though
                // TagLib reports sample rate, channels, and duration from STREAMINFO alone.
                const auto makeHeaderOnlyFlac = []() {
                    QByteArray flac;
                    flac.reserve(42);
                    flac.append("fLaC", 4);
                    const char blockHeader[4] = {char(0x80), 0x00, 0x00, 0x22};
                    flac.append(blockHeader, 4);
                    // Min/max block size = 4096, min/max frame size = 0.
                    const char blockAndFrame[10] = {0x10, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
                    flac.append(blockAndFrame, 10);
                    // 48000 Hz (20 bits), 2 channels (3 bits: 1), 16 bps (5 bits: 15), 12000 samples (36 bits = 250ms).
                    const std::uint64_t packed = (std::uint64_t(48000) << 44)
                        | (std::uint64_t(1) << 41)
                        | (std::uint64_t(15) << 36)
                        | std::uint64_t(12000);
                    for (int shift = 56; shift >= 0; shift -= 8)
                        flac.append(static_cast<char>((packed >> shift) & 0xffu));
                    flac.append(QByteArray(16, '\0'));
                    require(flac.size() == 42, "Header-only FLAC fixture must be exactly 42 bytes");
                    return flac;
                };
                const QByteArray zeroFrameFlacBytes = makeHeaderOnlyFlac();
                require(QFile::remove(stubAlbum + u"/rated-match.flac"_s)
                    && QFile::remove(stubAlbum + u"/rated-pub.flac"_s),
                    "Could not remove exact-path 0-byte stubs");
                const QString zeroFramePath = stubAlbum + u"/different.flac"_s;
                {
                    QFile headerOnly(zeroFramePath);
                    require(headerOnly.open(QIODevice::WriteOnly | QIODevice::Truncate)
                        && headerOnly.write(zeroFrameFlacBytes) == 42,
                        "Could not write 42-byte STREAMINFO-only FLAC stub");
                    headerOnly.close();
                    TagLib::FileRef tlRef(QFile::encodeName(zeroFramePath).constData(), true);
                    require(!tlRef.isNull() && tlRef.audioProperties() != nullptr
                        && tlRef.audioProperties()->sampleRate() == 48000
                        && tlRef.audioProperties()->channels() == 2
                        && tlRef.audioProperties()->lengthInMilliseconds() == 250,
                        "42-byte STREAMINFO-only FLAC fixture did not trigger TagLib header properties");
                    const int probeFd = ::open(QFile::encodeName(zeroFramePath).constData(), O_RDONLY | O_CLOEXEC);
                    require(probeFd >= 0, "Could not open 42-byte FLAC fixture for frame probe");
                    const auto closeProbe = qScopeGuard([&] { close(probeFd); });
                    require(!d::RatingPublicationProof::hasDecodableAudioFrame(probeFd, "different.flac"),
                        "hasDecodableAudioFrame accepted 42-byte zero-frame FLAC");
                }
                {
                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    const auto directHeaderM = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), stubMatchIntent, stubMatchAttempt,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), false));
                    });
                    const auto directHeaderP = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), stubPubIntent, stubPubAttempt,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), true));
                    });
                    require(!directHeaderM && directHeaderM.error().code == d::CoreErrorCode::StaleRevision
                        && !directHeaderP && directHeaderP.error().code == d::CoreErrorCode::StaleRevision,
                        "42-byte zero-frame FLAC in unscanned substitute root allowed direct ExternalConflict");
                }
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    waitRatingIdle(runtime);
                    const auto mRow = queryIntent(stubMatchIntent);
                    const auto pRow = queryIntent(stubPubIntent);
                    require(mRow.size() == 1 && mRow[0][0] == std::string("0") && mRow[0][1] == std::string("0")
                        && pRow.size() == 1 && pRow[0][0] == std::string("0") && pRow[0][1] == std::string("0"),
                        "42-byte zero-frame FLAC in unscanned substitute root settled ExternalConflict during recovery");
                    require(QFileInfo::exists(stubAwayBackup) && digest(stubAwayBackup) == stubPubBackupDigest,
                        "Deferred 42-byte zero-frame FLAC recovery disturbed side/original");
                    runtime.stop();
                }

                // Forced native rescan of a substitute root containing only a 0-byte file OR only
                // the 42-byte zero-frame FLAC records a succeeded walk in ops_binding_root with
                // failed capture and zero valid captures; it must NEVER confirm the substitute root.
                struct stat subRootStat {};
                require(lstat(QFile::encodeName(stubRoot).constData(), &subRootStat) == 0,
                    "Could not stat substitute root before forced rescan");
                for (const bool testHeaderOnly : {false, true}) {
                    require(QDir(stubAlbum).removeRecursively() && QDir().mkpath(stubAlbum),
                        "Could not reset substitute album for scanned-stub test");
                    const QString subFileName = testHeaderOnly ? u"different.flac"_s : u"other.flac"_s;
                    {
                        QFile subFile(stubAlbum + u"/"_s + subFileName);
                        require(subFile.open(QIODevice::WriteOnly | QIODevice::Truncate),
                            "Could not create substitute file for forced rescan");
                        if (testHeaderOnly)
                            require(subFile.write(zeroFrameFlacBytes) == 42, "Could not write 42-byte FLAC for forced rescan");
                    }
                    {
                        ScanRuntime runtime(profile, generation);
                        runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                        const auto outcome = runtime.scan(stubRoot, true);
                        require(outcome.error.empty(), "Forced rescan of substitute stub root returned scan error");
                        waitRatingIdle(runtime);
                        const auto walkState = coreSql(profile, generation,
                            "SELECT sr.succeeded, br.device, br.inode, "
                            "EXISTS(SELECT 1 FROM ops_file_root_unavailable u WHERE u.root=r.root), "
                            "EXISTS(SELECT 1 FROM ops_file_failure f JOIN ops_file_placement p ON p.file_rid=f.file_rid "
                            "  WHERE p.root=r.root AND p.relative_path=?2 AND f.version=p.version), "
                            "EXISTS(SELECT 1 FROM ops_file_capture c JOIN ops_file_placement p ON p.file_rid=c.file_rid "
                            "  WHERE p.root=r.root AND p.relative_path=?2) "
                            "FROM ops_file_root r "
                            "JOIN ops_file_scan_result sr ON sr.root=r.root AND sr.epoch=r.epoch "
                            "JOIN ops_binding_root br ON br.root=r.root AND br.epoch=r.epoch "
                            "WHERE r.absolute_path=?1",
                            {stubRoot.toStdString(), ("album/" + subFileName).toStdString()});
                        require(walkState.size() == 1
                            && walkState[0][0] == std::string("1")
                            && walkState[0][1] == std::to_string(subRootStat.st_dev)
                            && walkState[0][2] == std::to_string(subRootStat.st_ino)
                            && walkState[0][3] == std::string("0")
                            && walkState[0][4] == std::string("1")
                            && walkState[0][5] == std::string("0"),
                            "Forced rescan of unreadable stub did not record succeeded walk + capture failure with no capture");
                        const auto mRow = queryIntent(stubMatchIntent);
                        const auto pRow = queryIntent(stubPubIntent);
                        require(mRow.size() == 1 && mRow[0][0] == std::string("0") && mRow[0][1] == std::string("0")
                            && pRow.size() == 1 && pRow[0][0] == std::string("0") && pRow[0][1] == std::string("0"),
                            "Forced rescan of unreadable stub substitute root settled ExternalConflict instead of deferring");
                        require(QFileInfo::exists(stubAwayBackup) && digest(stubAwayBackup) == stubPubBackupDigest,
                            "Deferred scanned-stub recovery disturbed side/original");
                        runtime.stop();
                    }
                    {
                        auto writer = open(path, d::DomainOpen::ExistingPair);
                        const auto directScannedM = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                            take(writer->settleRatingPublication(writer->aliveToken(), stubMatchIntent, stubMatchAttempt,
                                d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), false));
                        });
                        const auto directScannedP = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                            take(writer->settleRatingPublication(writer->aliveToken(), stubPubIntent, stubPubAttempt,
                                d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), true));
                        });
                        require(!directScannedM && directScannedM.error().code == d::CoreErrorCode::StaleRevision
                            && !directScannedP && directScannedP.error().code == d::CoreErrorCode::StaleRevision,
                            "Direct settlement confirmed scanned substitute root whose only audio candidate failed capture");
                    }
                }

                // Restore original directory, rescan, and restart: both 85 and 87 settle cleanly.
                require(QDir(stubRoot).removeRecursively() && QDir().rename(stubAway, stubRoot),
                    "Could not restore original unreadable-audio-stub root");
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    runtime.scan(stubRoot);
                    require(QTest::qWaitFor([&] {
                        const auto mRow = queryIntent(stubMatchIntent);
                        const auto pRow = queryIntent(stubPubIntent);
                        return mRow.size() == 1 && mRow[0][0] == std::string("11") && mRow[0][1] == std::string("1")
                            && pRow.size() == 1 && pRow[0][0] == std::string("12") && pRow[0][1] == std::string("1");
                    }, 10000), "Restored root after unreadable-audio stub deferral did not settle Matching and Published");
                    waitRatingIdle(runtime);
                    require(QDir(stubAlbum).entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                        "Restored root after unreadable-audio stub deferral did not retire side/original");
                    require(digest(stubMatch) == stubMatchDigest && digest(stubPub) == stubPubDigest,
                        "Restored root after unreadable-audio stub deferral altered file digests");
                    {
                        TagLib::FileRef refM(QFile::encodeName(stubMatch).constData(), false);
                        TagLib::FileRef refP(QFile::encodeName(stubPub).constData(), false);
                        require(!refM.isNull() && refM.file()->properties().value("RATING") == TagLib::StringList("85")
                            && !refP.isNull() && refP.file()->properties().value("RATING") == TagLib::StringList("87"),
                            "Restored root after unreadable-audio stub deferral did not preserve RATING 85 and 87");
                    }
                    runtime.stop();
                }

                // Positive control: an unscanned substitute root containing a genuine playable FLAC
                // at album/different.flac must confirm reachability and settle ExternalConflict (15, 1).
                const auto validReplRoot = area + u"/valid-playable-repl-root"_s;
                const auto validReplAway = area + u"/valid-playable-repl-away"_s;
                const auto validReplAlbum = validReplRoot + u"/album"_s;
                const auto cleanValidRepl = qScopeGuard([&] {
                    QDir(validReplRoot).removeRecursively();
                    QDir(validReplAway).removeRecursively();
                });
                require(QDir().mkpath(validReplAlbum), "Could not create valid playable replacement root");
                const auto vrMatch = makeRated(validReplAlbum, u"rated-match.flac"_s, "Valid Repl Match", "1");
                const auto vrPub = makeRated(validReplAlbum, u"rated-pub.flac"_s, "Valid Repl Pub", "2");
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.scan(validReplRoot);
                    runtime.stop();
                }
                std::int64_t vrMatchIntent = 0, vrPubIntent = 0;
                {
                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    std::string mAttempt, pAttempt;
                    const auto mOut = take(submit<d::CoreCommandOutcome>(*writer,
                        ratingCommand(corePath, vrMatch, id("edit"), 85)));
                    vrMatchIntent = mOut.ratingTargets.front().id;
                    mAttempt = id("edit");
                    take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{mAttempt,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, vrMatchIntent, {}}, {}}));
                    auto mStage = scanner::prepareCoreRatingMirror(corePath, vrMatchIntent, mAttempt, stageRoot.toStdString());
                    require(mStage.has_value(), "Could not prepare valid-repl 85 mirror");
                    auto mPub = scanner::RatingFilePublication::prepare(*mStage);
                    require(mPub.has_value() && !mPub->hasStage(), "Expected no-op manifest for valid-repl 85");
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer->recordRatingJournal(writer->aliveToken(), mStage->claim(), mPub->manifest(), std::move(reply)));
                    }));

                    const auto pOut = take(submit<d::CoreCommandOutcome>(*writer,
                        ratingCommand(corePath, vrPub, id("edit"), 87)));
                    vrPubIntent = pOut.ratingTargets.front().id;
                    pAttempt = id("edit");
                    take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{pAttempt,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, vrPubIntent, {}}, {}}));
                    auto pStage = scanner::prepareCoreRatingMirror(corePath, vrPubIntent, pAttempt, stageRoot.toStdString());
                    require(pStage.has_value(), "Could not prepare valid-repl 87 mirror");
                    auto pPub = scanner::RatingFilePublication::prepare(*pStage);
                    require(pPub.has_value() && pPub->hasStage(), "Expected staged manifest for valid-repl 87");
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer->recordRatingJournal(writer->aliveToken(), pStage->claim(), pPub->manifest(), std::move(reply)));
                    }));
                    require(pPub->publish() == scanner::RatingFilePublication::State::Published,
                        "Could not publish valid-repl 87 fixture");

                    require(QDir().rename(validReplRoot, validReplAway) && QDir().mkpath(validReplAlbum),
                        "Could not expose unscanned genuine replacement root");
                    const auto differentPlayable = makeRated(validReplAlbum, u"different.flac"_s, "Genuine Replacement", "3");
                    const int playFd = ::open(QFile::encodeName(differentPlayable).constData(), O_RDONLY | O_CLOEXEC);
                    require(playFd >= 0, "Could not open genuine playable FLAC control");
                    const auto closePlay = qScopeGuard([&] { close(playFd); });
                    require(d::RatingPublicationProof::hasDecodableAudioFrame(playFd, "different.flac"),
                        "hasDecodableAudioFrame rejected genuine playable FLAC");
                }
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    require(QTest::qWaitFor([&] {
                        const auto mRow = queryIntent(vrMatchIntent);
                        const auto pRow = queryIntent(vrPubIntent);
                        return mRow.size() == 1 && mRow[0][0] == std::string("15") && mRow[0][1] == std::string("1")
                            && pRow.size() == 1 && pRow[0][0] == std::string("15") && pRow[0][1] == std::string("1");
                    }, 10000), "Unscanned genuine playable FLAC replacement did not settle ExternalConflict (15, 1)");
                    waitRatingIdle(runtime);
                    runtime.stop();
                }

                // Playable FLAC with large embedded artwork (> 9.5 MiB PNG PICTURE block)
                // must decode cleanly during scans and recover interrupted published ratings
                // to Published (12, 1) with side/original retired, while zero-frame FLACs
                // (both 42-byte STREAMINFO-only and large-artwork zero-frame) stay rejected
                // and budget-exhausted probes report Inconclusive rather than NoDecodableAudio.
                {
                    const auto artRoot = area + u"/large-artwork-root"_s;
                    const auto artAlbum = artRoot + u"/album"_s;
                    const auto cleanArt = qScopeGuard([&] { QDir(artRoot).removeRecursively(); });
                    require(QDir().mkpath(artAlbum), "Could not create large-artwork regression root");

                    constexpr int coverWidth = 1850;
                    constexpr int coverHeight = 1850;
                    QByteArray pngBytes;
                    {
                        png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
                        require(png != nullptr, "Could not create libpng write struct");
                        png_infop info = png_create_info_struct(png);
                        require(info != nullptr, "Could not create libpng info struct");
                        const auto freePng = qScopeGuard([&] { png_destroy_write_struct(&png, &info); });
                        require(setjmp(png_jmpbuf(png)) == 0, "libpng write failed for large artwork");
                        png_set_write_fn(png, &pngBytes,
                            [](png_structp p, png_bytep data, png_size_t length) {
                                static_cast<QByteArray *>(png_get_io_ptr(p))->append(
                                    reinterpret_cast<const char *>(data), static_cast<qsizetype>(length));
                            },
                            [](png_structp) {});
                        png_set_compression_level(png, 0);
                        png_set_IHDR(png, info, coverWidth, coverHeight, 8, PNG_COLOR_TYPE_RGB,
                            PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
                        png_write_info(png, info);
                        std::vector<png_byte> row(static_cast<std::size_t>(coverWidth) * 3U);
                        for (int x = 0; x < coverWidth; ++x) {
                            row[static_cast<std::size_t>(x) * 3U + 0U] = 0x2a;
                            row[static_cast<std::size_t>(x) * 3U + 1U] = 0x5c;
                            row[static_cast<std::size_t>(x) * 3U + 2U] = 0x8f;
                        }
                        for (int y = 0; y < coverHeight; ++y) png_write_row(png, row.data());
                        png_write_end(png, nullptr);
                    }
                    require(pngBytes.size() > 9 * 1024 * 1024 + 512 * 1024,
                        "Synthetic embedded PNG artwork must exceed 9.5 MiB");

                    const auto largeCoverFlac = makeRated(artAlbum, u"large-cover.flac"_s, "Large Cover Track", "1");
                    {
                        TagLib::FLAC::File flacFile(QFile::encodeName(largeCoverFlac).constData());
                        require(flacFile.isValid(), "Could not open FLAC fixture to embed large PNG cover");
                        auto *pic = new TagLib::FLAC::Picture();
                        pic->setType(TagLib::FLAC::Picture::FrontCover);
                        pic->setMimeType("image/png");
                        pic->setWidth(coverWidth);
                        pic->setHeight(coverHeight);
                        pic->setColorDepth(24);
                        pic->setData(TagLib::ByteVector(pngBytes.constData(),
                            static_cast<unsigned int>(pngBytes.size())));
                        flacFile.addPicture(pic);
                        require(flacFile.save(), "Could not save FLAC fixture with > 9.5 MiB PICTURE block");
                    }
                    require(QFileInfo(largeCoverFlac).size() > 9 * 1024 * 1024 + 512 * 1024,
                        "Large-cover FLAC file size did not exceed 9.5 MiB");
                    {
                        const int fd = ::open(QFile::encodeName(largeCoverFlac).constData(), O_RDONLY | O_CLOEXEC);
                        require(fd >= 0, "Could not open large-cover FLAC for frame probe");
                        const auto closeFd = qScopeGuard([&] { close(fd); });
                        require(d::RatingPublicationProof::hasDecodableAudioFrame(fd, "large-cover.flac"),
                            "hasDecodableAudioFrame rejected playable FLAC with > 9.5 MiB embedded artwork");
                        require(d::RatingPublicationProof::probeDecodableAudioFrame(fd, "large-cover.flac")
                            == d::RatingPublicationProof::AudioFrameProbeResult::Decodable,
                            "probeDecodableAudioFrame did not return Decodable for large-cover FLAC");
                        require(d::RatingPublicationProof::probeDecodableAudioFrame(fd, "large-cover.flac", 16)
                            == d::RatingPublicationProof::AudioFrameProbeResult::Inconclusive,
                            "probeDecodableAudioFrame did not return Inconclusive when read budget was exhausted");
                    }

                    // Multi-picture FLAC exceeding 32 MiB of embedded artwork must also probe cleanly.
                    const auto hugeCoverFlac = area + u"/huge-cover-32mb.flac"_s;
                    const auto cleanHuge = qScopeGuard([&] { QFile::remove(hugeCoverFlac); });
                    require(QFile::copy(largeCoverFlac, hugeCoverFlac), "Could not clone large-cover FLAC");
                    {
                        TagLib::FLAC::File flacFile(QFile::encodeName(hugeCoverFlac).constData());
                        require(flacFile.isValid(), "Could not open 32 MiB artwork test FLAC");
                        for (int extra = 0; extra < 3; ++extra) {
                            auto *pic = new TagLib::FLAC::Picture();
                            pic->setType(TagLib::FLAC::Picture::BackCover);
                            pic->setMimeType("image/png");
                            pic->setWidth(coverWidth);
                            pic->setHeight(coverHeight);
                            pic->setColorDepth(24);
                            pic->setData(TagLib::ByteVector(pngBytes.constData(),
                                static_cast<unsigned int>(pngBytes.size())));
                            flacFile.addPicture(pic);
                        }
                        require(flacFile.save(), "Could not save > 32 MiB multi-PICTURE FLAC");
                    }
                    require(QFileInfo(hugeCoverFlac).size() > 32 * 1024 * 1024,
                        "Multi-PICTURE FLAC did not exceed 32 MiB");
                    {
                        const int fd = ::open(QFile::encodeName(hugeCoverFlac).constData(), O_RDONLY | O_CLOEXEC);
                        require(fd >= 0, "Could not open > 32 MiB artwork FLAC for probe");
                        const auto closeFd = qScopeGuard([&] { close(fd); });
                        require(d::RatingPublicationProof::hasDecodableAudioFrame(fd, "huge-cover-32mb.flac"),
                            "hasDecodableAudioFrame rejected playable FLAC with > 32 MiB embedded artwork");
                    }

                    // Negative control: > 9.5 MiB PICTURE block with zero audio frames must still be rejected.
                    const auto artZeroFrameFlac = area + u"/large-cover-zero-frames.flac"_s;
                    const auto cleanArtZero = qScopeGuard([&] { QFile::remove(artZeroFrameFlac); });
                    {
                        QByteArray noAudio = zeroFrameFlacBytes;
                        noAudio[4] = 0x00; // STREAMINFO is not the last metadata block.
                        const quint32 picLen = static_cast<quint32>(pngBytes.size());
                        const char picHdr[4] = {
                            char(0x86),
                            char((picLen >> 16) & 0xffu),
                            char((picLen >> 8) & 0xffu),
                            char(picLen & 0xffu),
                        };
                        QFile out(artZeroFrameFlac);
                        require(out.open(QIODevice::WriteOnly | QIODevice::Truncate)
                            && out.write(noAudio) == noAudio.size()
                            && out.write(picHdr, 4) == 4
                            && out.write(pngBytes) == pngBytes.size(),
                            "Could not write large-artwork zero-frame FLAC fixture");
                    }
                    {
                        const int fd = ::open(QFile::encodeName(artZeroFrameFlac).constData(), O_RDONLY | O_CLOEXEC);
                        require(fd >= 0, "Could not open large-artwork zero-frame FLAC for probe");
                        const auto closeFd = qScopeGuard([&] { close(fd); });
                        require(d::RatingPublicationProof::probeDecodableAudioFrame(fd, "large-cover-zero-frames.flac")
                            == d::RatingPublicationProof::AudioFrameProbeResult::NoDecodableAudio,
                            "probeDecodableAudioFrame did not reject large-artwork zero-frame FLAC");
                    }

                    // Normal native scan must capture the > 9.5 MiB artwork FLAC with zero ops_file_failure.
                    {
                        ScanRuntime runtime(profile, generation);
                        const auto scanRes = runtime.scan(artRoot);
                        require(scanRes.error.empty() && scanRes.enumerated == 1,
                            "Normal native scan failed to enumerate playable FLAC with > 9.5 MiB embedded artwork");
                        runtime.stop();
                    }
                    {
                        const auto capState = coreSql(profile, generation,
                            "SELECT p.present, p.pending, "
                            "EXISTS(SELECT 1 FROM ops_file_capture c WHERE c.file_rid=p.file_rid), "
                            "EXISTS(SELECT 1 FROM ops_file_failure f WHERE f.file_rid=p.file_rid) "
                            "FROM ops_file_placement p JOIN ops_file_root r ON r.root=p.root "
                            "WHERE r.absolute_path=?1 AND p.relative_path='album/large-cover.flac'",
                            {artRoot.toStdString()});
                        require(capState.size() == 1
                            && capState[0][0] == std::string("1")
                            && capState[0][1] == std::string("0")
                            && capState[0][2] == std::string("1")
                            && capState[0][3] == std::string("0"),
                            "Large-artwork FLAC scan did not produce clean capture with zero ops_file_failure");
                    }

                    // Interrupt an 85 -> 87 rating publication after disk replacement and before
                    // Core acknowledgement; restart must settle Published (12, 1) and retire side/original.
                    std::int64_t artPubIntent = 0;
                    QByteArray artPubDigest;
                    {
                        auto writer = open(path, d::DomainOpen::ExistingPair);
                        const auto pOut = take(submit<d::CoreCommandOutcome>(*writer,
                            ratingCommand(corePath, largeCoverFlac, id("edit"), 87)));
                        artPubIntent = pOut.ratingTargets.front().id;
                        const auto pAttempt = id("edit");
                        take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{pAttempt,
                            d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, artPubIntent, {}}, {}}));
                        auto pStage = scanner::prepareCoreRatingMirror(corePath, artPubIntent, pAttempt, stageRoot.toStdString());
                        require(pStage.has_value(), "Could not prepare 87 rating mirror for > 9.5 MiB artwork FLAC");
                        auto pPub = scanner::RatingFilePublication::prepare(*pStage);
                        require(pPub.has_value() && pPub->hasStage(),
                            "Could not prepare staged publication for > 9.5 MiB artwork FLAC");
                        take(await<d::CoreResult<void>>([&](auto reply) {
                            take(writer->recordRatingJournal(writer->aliveToken(), pStage->claim(), pPub->manifest(), std::move(reply)));
                        }));
                        require(pPub->publish() == scanner::RatingFilePublication::State::Published,
                            "Could not publish 87 rating to > 9.5 MiB artwork FLAC");
                        artPubDigest = digest(largeCoverFlac);
                        require(!QDir(artAlbum).entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                            "Expected pending side/original before restarted recovery on > 9.5 MiB artwork FLAC");
                    }
                    {
                        ScanRuntime runtime(profile, generation);
                        runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                        require(QTest::qWaitFor([&] {
                            const auto row = queryIntent(artPubIntent);
                            return row.size() == 1 && row[0][0] == std::string("12") && row[0][1] == std::string("1");
                        }, 10000), "Interrupted 87 publication on > 9.5 MiB artwork FLAC did not recover to Published (12, 1)");
                        waitRatingIdle(runtime);
                        require(QDir(artAlbum).entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                            "Recovered > 9.5 MiB artwork FLAC did not retire side/original");
                        require(digest(largeCoverFlac) == artPubDigest,
                            "Recovered > 9.5 MiB artwork FLAC altered published digest");
                        TagLib::FileRef ref(QFile::encodeName(largeCoverFlac).constData(), false);
                        require(!ref.isNull() && ref.file()->properties().value("RATING") == TagLib::StringList("87"),
                            "Recovered > 9.5 MiB artwork FLAC did not preserve RATING 87");
                        runtime.stop();
                    }
                }

                // Playable 48 kHz mono Opus with 2.5 ms packets and OpusHead pre_skip = 5760
                // must probe Decodable under default limits, report Inconclusive (not
                // NoDecodableAudio) when capped by maxAudioPackets before EOF, capture cleanly
                // during scans, and recover an interrupted 87 publication to Published (12, 1)
                // while zero-frame FLAC streams remain NoDecodableAudio.
                {
                    const auto opusRoot = area + u"/opus-preskip-root"_s;
                    const auto opusAlbum = opusRoot + u"/album"_s;
                    const auto cleanOpus = qScopeGuard([&] { QDir(opusRoot).removeRecursively(); });
                    require(QDir().mkpath(opusAlbum), "Could not create Opus pre-skip regression root");

                    const auto opusPath = opusAlbum + u"/preskip.opus"_s;
                    QProcess ffmpeg;
                    ffmpeg.start(u"ffmpeg"_s, {
                        u"-nostdin"_s, u"-v"_s, u"error"_s, u"-y"_s,
                        u"-f"_s, u"lavfi"_s, u"-i"_s, u"sine=frequency=440:sample_rate=48000:duration=2"_s,
                        u"-ac"_s, u"1"_s, u"-ar"_s, u"48000"_s,
                        u"-c:a"_s, u"libopus"_s, u"-frame_duration"_s, u"2.5"_s,
                        u"-metadata"_s, u"TITLE=PreSkip Opus Track"_s,
                        u"-metadata"_s, u"ARTIST=PreSkip Artist"_s,
                        u"-metadata"_s, u"ALBUM=PreSkip Album"_s,
                        u"-metadata"_s, u"TRACKNUMBER=1"_s,
                        u"-metadata"_s, u"RATING=85"_s,
                        u"-metadata"_s, u"FMPS_RATING=0.85"_s,
                        opusPath,
                    });
                    require(ffmpeg.waitForFinished(15000)
                        && ffmpeg.exitStatus() == QProcess::NormalExit && ffmpeg.exitCode() == 0,
                        "Could not generate 2.5 ms-packet Opus fixture: "
                            + ffmpeg.readAllStandardError().toStdString());

                    // Patch OpusHead pre_skip to 5760 samples and recompute the first Ogg page CRC.
                    {
                        QFile file(opusPath);
                        require(file.open(QIODevice::ReadWrite), "Could not open Opus fixture to patch pre_skip");
                        QByteArray bytes = file.readAll();
                        require(bytes.size() > 64 && bytes.startsWith("OggS"),
                            "Generated Opus fixture did not start with an Ogg page");
                        const auto segCount = static_cast<std::uint8_t>(bytes[26]);
                        const qsizetype payloadOff = 27 + segCount;
                        qsizetype payloadLen = 0;
                        require(bytes.size() > payloadOff + 19, "Ogg OpusHead page too short");
                        for (int i = 0; i < segCount; ++i)
                            payloadLen += static_cast<std::uint8_t>(bytes[27 + i]);
                        const qsizetype pageLen = payloadOff + payloadLen;
                        require(bytes.size() >= pageLen
                            && bytes.mid(payloadOff, 8) == QByteArrayLiteral("OpusHead"),
                            "First Ogg page did not contain OpusHead");
                        constexpr std::uint16_t highPreSkip = 5760u;
                        bytes[payloadOff + 10] = static_cast<char>(highPreSkip & 0xffu);
                        bytes[payloadOff + 11] = static_cast<char>((highPreSkip >> 8) & 0xffu);
                        bytes[22] = 0;
                        bytes[23] = 0;
                        bytes[24] = 0;
                        bytes[25] = 0;
                        std::uint32_t crc = 0;
                        for (qsizetype i = 0; i < pageLen; ++i) {
                            crc ^= static_cast<std::uint32_t>(static_cast<std::uint8_t>(bytes[i])) << 24;
                            for (int bit = 0; bit < 8; ++bit)
                                crc = (crc & 0x80000000u) ? ((crc << 1) ^ 0x04c11db7u) : (crc << 1);
                        }
                        bytes[22] = static_cast<char>(crc & 0xffu);
                        bytes[23] = static_cast<char>((crc >> 8) & 0xffu);
                        bytes[24] = static_cast<char>((crc >> 16) & 0xffu);
                        bytes[25] = static_cast<char>((crc >> 24) & 0xffu);
                        require(file.seek(0) && file.write(bytes) == bytes.size() && file.flush(),
                            "Could not rewrite patched OpusHead pre_skip page");
                    }

                    {
                        const int fd = ::open(QFile::encodeName(opusPath).constData(), O_RDONLY | O_CLOEXEC);
                        require(fd >= 0, "Could not open high pre-skip Opus for frame probe");
                        const auto closeFd = qScopeGuard([&] { close(fd); });
                        require(d::RatingPublicationProof::hasDecodableAudioFrame(fd, "preskip.opus"),
                            "hasDecodableAudioFrame rejected playable Opus with 2.5 ms packets and pre_skip=5760");
                        require(d::RatingPublicationProof::probeDecodableAudioFrame(fd, "preskip.opus")
                            == d::RatingPublicationProof::AudioFrameProbeResult::Decodable,
                            "probeDecodableAudioFrame did not return Decodable for high pre-skip Opus");
                        require(d::RatingPublicationProof::probeDecodableAudioFrame(
                                fd, "preskip.opus", 128ull * 1024 * 1024, 32)
                            == d::RatingPublicationProof::AudioFrameProbeResult::Inconclusive,
                            "Packet-limited audio probe returned NoDecodableAudio instead of Inconclusive");
                    }
                    // Retain true-EOF zero-frame FLAC rejection check.
                    {
                        const auto zfPath = area + u"/preskip-zero-frame-control.flac"_s;
                        const auto cleanZf = qScopeGuard([&] { QFile::remove(zfPath); });
                        QFile zf(zfPath);
                        require(zf.open(QIODevice::WriteOnly | QIODevice::Truncate)
                            && zf.write(zeroFrameFlacBytes) == zeroFrameFlacBytes.size(),
                            "Could not write 42-byte zero-frame FLAC control");
                        zf.close();
                        const int zfd = ::open(QFile::encodeName(zfPath).constData(), O_RDONLY | O_CLOEXEC);
                        require(zfd >= 0, "Could not open 42-byte zero-frame FLAC control");
                        const auto closeZfd = qScopeGuard([&] { close(zfd); });
                        require(d::RatingPublicationProof::probeDecodableAudioFrame(zfd, "zero-frame.flac")
                            == d::RatingPublicationProof::AudioFrameProbeResult::NoDecodableAudio,
                            "True-EOF 42-byte zero-frame FLAC was not rejected as NoDecodableAudio");
                    }

                    // Lazy audio-verify module contract: preflight, missing-module fail-closed,
                    // invalid-module fail-closed, and TagReader inconclusive classification.
                    {
                        const char *prevEnv = std::getenv("MUZAITEN_AUDIO_VERIFY_MODULE");
                        const bool hadPrevEnv = prevEnv != nullptr;
                        const std::string savedEnv = hadPrevEnv ? std::string(prevEnv) : std::string{};
                        const auto restoreEnv = qScopeGuard([&] {
                            if (hadPrevEnv)
                                ::setenv("MUZAITEN_AUDIO_VERIFY_MODULE", savedEnv.c_str(), 1);
                            else
                                ::unsetenv("MUZAITEN_AUDIO_VERIFY_MODULE");
                        });

                        const int validFd = ::open(QFile::encodeName(opusPath).constData(), O_RDONLY | O_CLOEXEC);
                        require(validFd >= 0, "Could not open valid Opus for audio-verify module checks");
                        const auto closeValidFd = qScopeGuard([&] { close(validFd); });

                        // 1. Default module preflight succeeds and returns empty error.
                        ::unsetenv("MUZAITEN_AUDIO_VERIFY_MODULE");
                        std::string modErr = "stale";
                        require(d::RatingPublicationProof::verifyAudioModuleAvailable(&modErr) && modErr.empty(),
                            "Default audio-verify module preflight failed: " + modErr);

                        // 2. Missing module override fails closed as Inconclusive (never NoDecodableAudio).
                        ::setenv("MUZAITEN_AUDIO_VERIFY_MODULE", "/nonexistent/libmuzaiten-audio-verify.so", 1);
                        modErr.clear();
                        require(!d::RatingPublicationProof::verifyAudioModuleAvailable(&modErr) && !modErr.empty(),
                            "Missing MUZAITEN_AUDIO_VERIFY_MODULE did not fail preflight with diagnostic");
                        const auto missingOutcome = d::probeAudioFdWithModule(
                            validFd, "preskip.opus", 128ull * 1024 * 1024, 1024);
                        require(missingOutcome.result == d::RatingPublicationProof::AudioFrameProbeResult::Inconclusive
                            && missingOutcome.moduleUnavailable && !missingOutcome.error.empty(),
                            "Missing audio-verify module did not return Inconclusive + moduleUnavailable");
                        require(!d::RatingPublicationProof::hasDecodableAudioFrame(validFd, "preskip.opus"),
                            "hasDecodableAudioFrame must fail closed when audio-verify module is missing");

                        // TagReader::readObserved must classify missing module as inconclusive, never invalid audio.
                        {
                            const std::string opusNative = opusPath.toStdString();
                            const auto sig = scanPathWitness(opusNative);
                            require(sig.has_value(), "Could not stat Opus fixture for missing-module TagReader check");
                            TagReader reader;
                            Track observedTrack;
                            MetadataBlob::FullMetadata observedMeta;
                            bool readInconclusive = false;
                            const auto observed = reader.readObserved(
                                opusNative, sig->signature, observedTrack, observedMeta, true, &readInconclusive);
                            require(!observed.has_value() && readInconclusive,
                                "TagReader::readObserved did not mark missing audio-verify module as inconclusive");
                        }

                        // 3. Invalid plain-text module fails dlopen and fails closed as Inconclusive.
                        const auto badModPath = area + u"/not-a-shared-module.txt"_s;
                        const auto cleanBadMod = qScopeGuard([&] { QFile::remove(badModPath); });
                        {
                            QFile badFile(badModPath);
                            require(badFile.open(QIODevice::WriteOnly | QIODevice::Truncate)
                                && badFile.write("plain text, not an ELF shared object\n") > 0,
                                "Could not write invalid audio-verify module fixture");
                        }
                        ::setenv("MUZAITEN_AUDIO_VERIFY_MODULE",
                            QFile::encodeName(badModPath).constData(), 1);
                        modErr.clear();
                        require(!d::RatingPublicationProof::verifyAudioModuleAvailable(&modErr) && !modErr.empty(),
                            "Plain-text audio-verify module did not fail preflight with dlopen diagnostic");
                        const auto badOutcome = d::probeAudioFdWithModule(
                            validFd, "preskip.opus", 128ull * 1024 * 1024, 1024);
                        require(badOutcome.result == d::RatingPublicationProof::AudioFrameProbeResult::Inconclusive
                            && badOutcome.moduleUnavailable && !badOutcome.error.empty(),
                            "Plain-text audio-verify module did not fail closed as Inconclusive");
                        require(!d::RatingPublicationProof::hasDecodableAudioFrame(validFd, "preskip.opus"),
                            "hasDecodableAudioFrame must fail closed for plain-text audio-verify module");

                        // 4. Restoring default env resumes normal decodable verification.
                        ::unsetenv("MUZAITEN_AUDIO_VERIFY_MODULE");
                        modErr.clear();
                        require(d::RatingPublicationProof::verifyAudioModuleAvailable(&modErr) && modErr.empty(),
                            "Audio-verify module did not recover after unsetting override: " + modErr);
                        require(d::RatingPublicationProof::probeDecodableAudioFrame(validFd, "preskip.opus")
                            == d::RatingPublicationProof::AudioFrameProbeResult::Decodable,
                            "probeDecodableAudioFrame did not return Decodable after restoring default module");
                    }

                    {
                        ScanRuntime runtime(profile, generation);
                        const auto scanRes = runtime.scan(opusRoot);
                        require(scanRes.error.empty() && scanRes.enumerated == 1,
                            "Native scan failed on playable high pre-skip Opus");
                        runtime.stop();
                    }
                    {
                        const auto capState = coreSql(profile, generation,
                            "SELECT p.present, p.pending, "
                            "EXISTS(SELECT 1 FROM ops_file_capture c WHERE c.file_rid=p.file_rid), "
                            "EXISTS(SELECT 1 FROM ops_file_failure f WHERE f.file_rid=p.file_rid) "
                            "FROM ops_file_placement p JOIN ops_file_root r ON r.root=p.root "
                            "WHERE r.absolute_path=?1 AND p.relative_path='album/preskip.opus'",
                            {opusRoot.toStdString()});
                        require(capState.size() == 1
                            && capState[0][0] == std::string("1")
                            && capState[0][1] == std::string("0")
                            && capState[0][2] == std::string("1")
                            && capState[0][3] == std::string("0"),
                            "High pre-skip Opus scan did not produce clean capture with zero ops_file_failure");
                    }

                    std::int64_t opusPubIntent = 0;
                    QByteArray opusPubDigest;
                    {
                        auto writer = open(path, d::DomainOpen::ExistingPair);
                        const auto pOut = take(submit<d::CoreCommandOutcome>(*writer,
                            ratingCommand(corePath, opusPath, id("edit"), 87)));
                        opusPubIntent = pOut.ratingTargets.front().id;
                        const auto pAttempt = id("edit");
                        take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{pAttempt,
                            d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, opusPubIntent, {}}, {}}));
                        auto pStage = scanner::prepareCoreRatingMirror(corePath, opusPubIntent, pAttempt, stageRoot.toStdString());
                        require(pStage.has_value(), "Could not prepare 87 mirror for high pre-skip Opus");
                        auto pPub = scanner::RatingFilePublication::prepare(*pStage);
                        require(pPub.has_value() && pPub->hasStage(),
                            "Could not prepare staged publication for high pre-skip Opus");
                        take(await<d::CoreResult<void>>([&](auto reply) {
                            take(writer->recordRatingJournal(writer->aliveToken(), pStage->claim(), pPub->manifest(), std::move(reply)));
                        }));
                        require(pPub->publish() == scanner::RatingFilePublication::State::Published,
                            "Could not publish 87 rating to high pre-skip Opus");
                        opusPubDigest = digest(opusPath);
                        require(!QDir(opusAlbum).entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                            "Expected pending side/original before restarted recovery on high pre-skip Opus");
                    }
                    {
                        ScanRuntime runtime(profile, generation);
                        runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                        require(QTest::qWaitFor([&] {
                            const auto row = queryIntent(opusPubIntent);
                            return row.size() == 1 && row[0][0] == std::string("12") && row[0][1] == std::string("1");
                        }, 10000), "Interrupted 87 publication on high pre-skip Opus did not recover to Published (12, 1)");
                        waitRatingIdle(runtime);
                        require(QDir(opusAlbum).entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                            "Recovered high pre-skip Opus did not retire side/original");
                        require(digest(opusPath) == opusPubDigest,
                            "Recovered high pre-skip Opus altered published digest");
                        TagLib::FileRef ref(QFile::encodeName(opusPath).constData(), false);
                        require(!ref.isNull() && ref.file()->properties().value("RATING") == TagLib::StringList("87"),
                            "Recovered high pre-skip Opus did not preserve RATING 87");
                        runtime.stop();
                    }
                }

                // Restoring a temporarily moved album or replaced file after worker
                // observation and right before Core settlement SELECT or beforeCommit
                // must reject the stale ExternalConflict with StaleRevision and settle
                // Matching (11, 1) / Published (12, 1) cleanly on retry, while genuine
                // deletions and replacements still settle ExternalConflict (15, 1).
                {
                    const auto raceRoot = area + u"/stale-conflict-race-root"_s;
                    const auto cleanRace = qScopeGuard([&] {
                        {
                            std::lock_guard lock(placementHookMutex);
                            onRatingSettlementSelect = {};
                            onRatingSettlementUpdate = {};
                            ratingSettlementSelectSkip = 0;
                            ratingSettlementUpdateSkip = 0;
                        }
                        QDir(raceRoot).removeRecursively();
                    });
                    const auto makeAlbumTrack = [&](const QString &albumName, const QString &fileName, const char *title) {
                        const auto dir = raceRoot + u"/"_s + albumName;
                        require(QDir().mkpath(dir), "Could not create stale-conflict race album");
                        return makeRated(dir, fileName, title, "1");
                    };

                    const auto selMatch = makeAlbumTrack(u"sel-match"_s, u"rated.flac"_s, "Select Race Match");
                    const auto selPub = makeAlbumTrack(u"sel-pub"_s, u"rated.flac"_s, "Select Race Pub");
                    const auto commitMatch = makeAlbumTrack(u"commit-match"_s, u"rated.flac"_s, "Commit Race Match");
                    const auto commitPub = makeAlbumTrack(u"commit-pub"_s, u"rated.flac"_s, "Commit Race Pub");
                    const auto replRaceMatch = makeAlbumTrack(u"repl-race-match"_s, u"rated.flac"_s, "Present Race Match");
                    const auto replRacePub = makeAlbumTrack(u"repl-race-pub"_s, u"rated.flac"_s, "Present Race Pub");
                    const auto genDelMatch = makeAlbumTrack(u"gen-del"_s, u"rated.flac"_s, "Genuine Delete Match");
                    const auto genReplPub = makeAlbumTrack(u"gen-repl"_s, u"rated.flac"_s, "Genuine Replace Pub");
                    makeRated(raceRoot, u"sibling.flac"_s, "Race Sibling", "9");
                    {
                        ScanRuntime runtime(profile, generation);
                        runtime.scan(raceRoot);
                        runtime.stop();
                    }

                    const auto stageRaceMatch = [&](d::DomainCoordinator &writer, const QString &filePath) {
                        const auto out = take(submit<d::CoreCommandOutcome>(writer,
                            ratingCommand(corePath, filePath, id("edit"), 85)));
                        const auto intentId = out.ratingTargets.front().id;
                        const auto attemptId = id("edit");
                        take(submit<d::CoreCommandOutcome>(writer, d::CoreCommand{attemptId,
                            d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                        auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot.toStdString());
                        require(stage.has_value(), "Could not prepare race 85 mirror");
                        auto pub = scanner::RatingFilePublication::prepare(*stage);
                        require(pub.has_value() && !pub->hasStage(), "Expected no-op manifest for race 85");
                        take(await<d::CoreResult<void>>([&](auto reply) {
                            take(writer.recordRatingJournal(writer.aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                        }));
                        return intentId;
                    };
                    const auto stageRacePub = [&](d::DomainCoordinator &writer, const QString &filePath,
                        QString *backupOut = nullptr) {
                        const auto out = take(submit<d::CoreCommandOutcome>(writer,
                            ratingCommand(corePath, filePath, id("edit"), 87)));
                        const auto intentId = out.ratingTargets.front().id;
                        const auto attemptId = id("edit");
                        take(submit<d::CoreCommandOutcome>(writer, d::CoreCommand{attemptId,
                            d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                        auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot.toStdString());
                        require(stage.has_value(), "Could not prepare race 87 mirror");
                        auto pub = scanner::RatingFilePublication::prepare(*stage);
                        require(pub.has_value() && pub->hasStage(), "Expected staged manifest for race 87");
                        if (backupOut)
                            *backupOut = QFile::decodeName(pub->originalBackupPath().c_str());
                        take(await<d::CoreResult<void>>([&](auto reply) {
                            take(writer.recordRatingJournal(writer.aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                        }));
                        require(pub->publish() == scanner::RatingFilePublication::State::Published,
                            "Could not publish race 87 fixture");
                        return intentId;
                    };

                    // Cases 2a & 2b: album renamed aside, restored at settlement SELECT or beforeCommit.
                    struct AlbumRaceCase {
                        QString filePath;
                        bool published;
                        bool atUpdate;
                        const char *label;
                    };
                    for (const auto &rc : {
                            AlbumRaceCase{selMatch, false, false, "select-85"},
                            AlbumRaceCase{selPub, true, false, "select-87"},
                            AlbumRaceCase{commitMatch, false, true, "beforeCommit-85"},
                            AlbumRaceCase{commitPub, true, true, "beforeCommit-87"},
                        }) {
                        std::int64_t raceIntent = 0;
                        {
                            auto writer = open(path, d::DomainOpen::ExistingPair);
                            raceIntent = rc.published ? stageRacePub(*writer, rc.filePath)
                                                      : stageRaceMatch(*writer, rc.filePath);
                        }
                        const auto expectedDigest = digest(rc.filePath);
                        struct stat origStat {};
                        require(lstat(QFile::encodeName(rc.filePath).constData(), &origStat) == 0,
                            "Could not stat stale-conflict race fixture");
                        const auto albumDir = QFileInfo(rc.filePath).absolutePath();
                        const auto asideDir = albumDir + u"-aside"_s;
                        require(QDir().rename(albumDir, asideDir),
                            "Could not rename album aside for stale-conflict race");
                        std::atomic_int hookFired{0};
                        {
                            std::lock_guard lock(placementHookMutex);
                            auto restoreHook = [asideDir, albumDir, &hookFired] {
                                require(QDir().rename(asideDir, albumDir),
                                    "Could not restore album inside settlement hook");
                                hookFired.fetch_add(1);
                            };
                            if (rc.atUpdate) {
                                ratingSettlementUpdateSkip = 0;
                                onRatingSettlementUpdate = std::move(restoreHook);
                            } else {
                                ratingSettlementSelectSkip = 0;
                                onRatingSettlementSelect = std::move(restoreHook);
                            }
                        }
                        {
                            ScanRuntime runtime(profile, generation);
                            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                            const std::string expectedDisp = rc.published ? "12" : "11";
                            require(QTest::qWaitFor([&] {
                                const auto row = queryIntent(raceIntent);
                                return row.size() == 1 && row[0][0] == expectedDisp && row[0][1] == std::string("1");
                            }, 10000), std::string("Stale ExternalConflict race did not recover cleanly for ") + rc.label);
                            waitRatingIdle(runtime);
                            runtime.stop();
                        }
                        require(hookFired.load() == 1,
                            std::string("Settlement race hook did not fire exactly once for ") + rc.label);
                        struct stat restoredStat {};
                        require(lstat(QFile::encodeName(rc.filePath).constData(), &restoredStat) == 0
                            && restoredStat.st_ino == origStat.st_ino
                            && digest(rc.filePath) == expectedDigest,
                            std::string("Recovered file identity or digest changed for ") + rc.label);
                        require(QDir(albumDir).entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                            std::string("Recovered publication retained side/original for ") + rc.label);
                        TagLib::FileRef ref(QFile::encodeName(rc.filePath).constData(), false);
                        const char *expectedRating = rc.published ? "87" : "85";
                        require(!ref.isNull() && ref.file()->properties().value("RATING") == TagLib::StringList(expectedRating),
                            std::string("Recovered file did not preserve expected RATING for ") + rc.label);
                    }

                    // Case 2c: present-file conflict (temporary replacement album with a
                    // different regular file at the target locator) restored at settlement
                    // SELECT must fail with StaleRevision and settle cleanly on retry.
                    for (const bool isPub : {false, true}) {
                        const auto &targetFile = isPub ? replRacePub : replRaceMatch;
                        std::int64_t raceIntent = 0;
                        {
                            auto writer = open(path, d::DomainOpen::ExistingPair);
                            raceIntent = isPub ? stageRacePub(*writer, targetFile)
                                               : stageRaceMatch(*writer, targetFile);
                        }
                        const auto expectedDigest = digest(targetFile);
                        struct stat origStat {};
                        require(lstat(QFile::encodeName(targetFile).constData(), &origStat) == 0,
                            "Could not stat present-file conflict race fixture");
                        const auto albumDir = QFileInfo(targetFile).absolutePath();
                        const auto asideDir = albumDir + u"-aside"_s;
                        const auto trashDir = albumDir + u"-temp-repl"_s;
                        require(QDir().rename(albumDir, asideDir) && QDir().mkpath(albumDir),
                            "Could not substitute temporary replacement album for present-file conflict race");
                        makeRated(albumDir, u"rated.flac"_s, "Temporary Replacement", "7");
                        std::atomic_int hookFired{0};
                        {
                            std::lock_guard lock(placementHookMutex);
                            ratingSettlementSelectSkip = 0;
                            onRatingSettlementSelect = [albumDir, asideDir, trashDir, &hookFired] {
                                require(QDir().rename(albumDir, trashDir)
                                    && QDir().rename(asideDir, albumDir),
                                    "Could not restore original album over present-file replacement inside SELECT hook");
                                hookFired.fetch_add(1);
                            };
                        }
                        {
                            ScanRuntime runtime(profile, generation);
                            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                            const std::string expectedDisp = isPub ? "12" : "11";
                            require(QTest::qWaitFor([&] {
                                const auto row = queryIntent(raceIntent);
                                return row.size() == 1 && row[0][0] == expectedDisp && row[0][1] == std::string("1");
                            }, 10000), "Present-file conflict race did not recover cleanly after file restoration");
                            waitRatingIdle(runtime);
                            runtime.stop();
                        }
                        QDir(trashDir).removeRecursively();
                        struct stat restoredStat {};
                        require(hookFired.load() == 1
                            && lstat(QFile::encodeName(targetFile).constData(), &restoredStat) == 0
                            && restoredStat.st_ino == origStat.st_ino
                            && digest(targetFile) == expectedDigest
                            && QDir(albumDir).entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                            "Present-file conflict race did not preserve original file and retire side directory");
                    }

                    // Case 2d: genuine deletion and genuine replacement controls still settle ExternalConflict (15, 1).
                    {
                        std::int64_t delIntent = 0, replIntent = 0;
                        QString genBackupPath;
                        const auto genOrigDigest = digest(genReplPub);
                        {
                            auto writer = open(path, d::DomainOpen::ExistingPair);
                            delIntent = stageRaceMatch(*writer, genDelMatch);
                            replIntent = stageRacePub(*writer, genReplPub, &genBackupPath);
                        }
                        const auto permanentRepl = makeRated(raceRoot, u"perm-repl.flac"_s, "Permanent Replacement", "8");
                        const auto permanentReplDigest = digest(permanentRepl);
                        require(QFile::remove(genDelMatch)
                            && std::rename(QFile::encodeName(permanentRepl).constData(),
                                QFile::encodeName(genReplPub).constData()) == 0,
                            "Could not set up genuine deletion and replacement controls");
                        {
                            ScanRuntime runtime(profile, generation);
                            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                            require(QTest::qWaitFor([&] {
                                const auto dRow = queryIntent(delIntent);
                                const auto rRow = queryIntent(replIntent);
                                return dRow.size() == 1 && dRow[0][0] == std::string("15") && dRow[0][1] == std::string("1")
                                    && rRow.size() == 1 && rRow[0][0] == std::string("15") && rRow[0][1] == std::string("1");
                            }, 10000), "Genuine deletion and replacement controls did not settle ExternalConflict (15, 1)");
                            waitRatingIdle(runtime);
                            runtime.stop();
                        }
                        require(digest(genReplPub) == permanentReplDigest
                            && QFileInfo::exists(genBackupPath) && digest(genBackupPath) == genOrigDigest,
                            "Genuine replacement control disturbed replacement file or preserved side/original");
                    }
                }
            }
        }

        // Retargeting a replacement's inactive disc-3 track's plays-recording link to the original
        // recording must never allow historical slot recovery to import that replacement track or
        // release into the original file's assignments, for both positioned and unpositioned originals.
        {
            const auto relPath = std::string("sub/retarget-stranger-slot.flac");
            const auto targetPath = subDir.filePath(u"retarget-stranger-slot.flac"_s);
            media(subDir, u"retarget-stranger-slot.flac"_s);
            retag(targetPath, "Retarget Stranger Slot", "1", {});
            {
                TagLib::FileRef ref(QFile::encodeName(targetPath).constData(), false);
                require(!ref.isNull(), "Could not open retarget-stranger fixture for disc 1");
                auto props = ref.file()->properties();
                props.replace("DISCNUMBER", TagLib::StringList("1"));
                props.replace("RATING", TagLib::StringList("85"));
                props.replace("FMPS_RATING", TagLib::StringList("0.85"));
                require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                    "Could not write initial disc 1 tags on retarget-stranger fixture");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto disc1 = capture(corePath, mediaRoot, relPath);
            require(disc1.capture.track.has_value() && !disc1.edition.empty(),
                "Retarget-stranger fixture lacked initial disc 1 track");
            {
                TagLib::FileRef ref(QFile::encodeName(targetPath).constData(), false);
                require(!ref.isNull(), "Could not open retarget-stranger fixture for disc 2");
                auto props = ref.file()->properties();
                props.replace("DISCNUMBER", TagLib::StringList("2"));
                require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                    "Could not write disc 2 tag on retarget-stranger fixture");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot, true);
                runtime.stop();
            }
            const auto disc2 = capture(corePath, mediaRoot, relPath);
            require(disc2.capture.recording == disc1.capture.recording && disc2.capture.track.has_value()
                && *disc2.capture.track != *disc1.capture.track,
                "Retarget-stranger fixture did not establish distinct disc 2 slot");
            {
                TagLib::FileRef ref(QFile::encodeName(targetPath).constData(), false);
                require(!ref.isNull(), "Could not open retarget-stranger fixture to strip DISCNUMBER");
                auto props = ref.file()->properties();
                props.erase("DISCNUMBER");
                require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                    "Could not strip DISCNUMBER on retarget-stranger fixture");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot, true);
                runtime.stop();
            }
            std::int64_t intentId = 0;
            std::string strangerDisc3Track;
            std::string strangerDisc3Edition;
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto install = take(take(d::CoreStore::open(corePath)).installation());
                const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                    ratingCommand(corePath, targetPath, id("edit"), 87)));
                intentId = outcome.ratingTargets.front().id;
                const auto attemptId = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptId,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot.toStdString());
                require(stage.has_value(), "Could not prepare retarget-stranger rating mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare retarget-stranger publication");
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish retarget-stranger fixture");

                const auto savedPublished = area + u"/saved-retarget-stranger.flac"_s;
                const auto strangerPath = area + u"/stranger-retarget-slot.flac"_s;
                QProcess ffmpeg;
                ffmpeg.start(u"ffmpeg"_s, {u"-v"_s, u"error"_s, u"-f"_s, u"lavfi"_s,
                    u"-i"_s, u"sine=frequency=947:sample_rate=48000"_s,
                    u"-t"_s, u"0.35"_s, u"-threads"_s, u"1"_s, u"-c:a"_s, u"flac"_s, strangerPath});
                require(ffmpeg.waitForFinished(10000) && ffmpeg.exitCode() == 0,
                    "Could not create replacement for retarget-stranger test");
                {
                    TagLib::FileRef ref(QFile::encodeName(strangerPath).constData(), false);
                    require(!ref.isNull(), "Could not tag replacement disc 3 for retarget-stranger test");
                    TagLib::PropertyMap props;
                    props.insert("TITLE", TagLib::String("Retarget Stranger"));
                    props.insert("ALBUM", TagLib::String("Retarget Stranger Album"));
                    props.insert("DISCNUMBER", TagLib::String("3"));
                    props.insert("TRACKNUMBER", TagLib::String("1"));
                    require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                        "Could not save replacement disc 3 tags for retarget-stranger test");
                }
                require(QFile::rename(targetPath, savedPublished) && QFile::rename(strangerPath, targetPath),
                    "Could not swap replacement into retarget-stranger path");
                runScannerCapture(*writer, targetPath, relPath, true);
                const auto strangerD3 = capture(corePath, mediaRoot, relPath);
                require(strangerD3.capture.recording != disc1.capture.recording && strangerD3.capture.track.has_value(),
                    "Replacement disc 3 capture did not detach from original recording");
                strangerDisc3Track = *strangerD3.capture.track;
                strangerDisc3Edition = strangerD3.edition;

                // Advance replacement to disc 4 so replacement's disc-3 file-of becomes Inactive (0).
                {
                    TagLib::FileRef ref(QFile::encodeName(targetPath).constData(), false);
                    require(!ref.isNull(), "Could not retag replacement to disc 4");
                    auto props = ref.file()->properties();
                    props.replace("DISCNUMBER", TagLib::StringList("4"));
                    require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                        "Could not save replacement disc 4 tag");
                }
                runScannerCapture(*writer, targetPath, relPath, true);
                require(take(take(d::CoreStore::open(corePath)).linkHeads(
                    {disc1.placement.handle.file, "file-of", d::EntityTarget{strangerDisc3Track}})).state
                        == d::LinkState::Inactive,
                    "Replacement disc 3 file-of did not become Inactive (0) after disc 4 capture");

                // Independently retarget the replacement's inactive disc-3 track to play the original recording.
                const auto replPlayHeads = take(take(d::CoreStore::open(corePath)).linkHeads(
                    {strangerDisc3Track, "plays-recording", d::EntityTarget{strangerD3.capture.recording}}));
                require(replPlayHeads.heads.ids.size() == 1,
                    "Expected single accepted plays-recording head on replacement disc 3 track");
                write(*writer, id("edit"), {
                    link(id("link"), install.writerOrigin, strangerDisc3Track, "plays-recording",
                        strangerD3.capture.recording, "retracted", replPlayHeads.heads.ids.front()),
                    link(id("link"), install.writerOrigin, strangerDisc3Track, "plays-recording",
                        disc1.capture.recording, "accepted")});
                require(QFile::rename(targetPath, strangerPath) && QFile::rename(savedPublished, targetPath),
                    "Could not restore published inode for retarget-stranger test");
                QFile::remove(strangerPath);
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(QTest::qWaitFor([&] {
                    const auto rows = coreSql(profile, generation,
                        "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                        "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                        {std::to_string(intentId)});
                    return rows.size() == 1 && rows[0][0] == std::string("12") && rows[0][1] == std::string("1");
                }, 10000), "Retarget-stranger bounce recovery did not settle Published (12, 1)");
                waitRatingIdle(runtime);
                require(subDir.entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                    "Retarget-stranger bounce recovery did not retire side directory");

                // Setting DISCNUMBER=1 must still reuse original disc 1 slot (same-capture provenance).
                {
                    TagLib::FileRef ref(QFile::encodeName(targetPath).constData(), false);
                    require(!ref.isNull(), "Could not set DISCNUMBER=1 on retarget-stranger fixture");
                    auto props = ref.file()->properties();
                    props.replace("DISCNUMBER", TagLib::StringList("1"));
                    require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                        "Could not save DISCNUMBER=1 on retarget-stranger fixture");
                }
                runtime.scan(mediaRoot, true);
                const auto backToDisc1 = capture(corePath, mediaRoot, relPath);
                require(backToDisc1.capture.recording == disc1.capture.recording
                    && backToDisc1.capture.track == disc1.capture.track && backToDisc1.edition == disc1.edition,
                    "Same-capture provenance failed to reuse original disc 1 slot");

                // Setting DISCNUMBER=3 for the first time must mint a fresh disc 3 track and release,
                // leaving the retargeted replacement disc 3 track Inactive (0).
                {
                    TagLib::FileRef ref(QFile::encodeName(targetPath).constData(), false);
                    require(!ref.isNull(), "Could not set DISCNUMBER=3 on retarget-stranger fixture");
                    auto props = ref.file()->properties();
                    props.replace("DISCNUMBER", TagLib::StringList("3"));
                    require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                        "Could not save DISCNUMBER=3 on retarget-stranger fixture");
                }
                runtime.scan(mediaRoot, true);
                const auto afterDisc3 = capture(corePath, mediaRoot, relPath);
                require(afterDisc3.capture.recording == disc1.capture.recording
                    && afterDisc3.capture.track.has_value()
                    && *afterDisc3.capture.track != strangerDisc3Track
                    && afterDisc3.edition != strangerDisc3Edition,
                    "Historical slot recovery imported a replacement's retargeted disc 3 track or release");
                require(take(take(d::CoreStore::open(corePath)).linkHeads(
                    {disc1.placement.handle.file, "file-of", d::EntityTarget{strangerDisc3Track}})).state
                        == d::LinkState::Inactive,
                    "Replacement's retargeted disc 3 track did not stay Inactive (0)");
                runtime.stop();
            }

            // Unpositioned original must also refuse importing a replacement's retargeted inactive track.
            const auto unposRel = std::string("sub/retarget-stranger-unpos.flac");
            const auto unposPath = subDir.filePath(u"retarget-stranger-unpos.flac"_s);
            media(subDir, u"retarget-stranger-unpos.flac"_s);
            {
                TagLib::FileRef ref(QFile::encodeName(unposPath).constData(), false);
                require(!ref.isNull(), "Could not open unpositioned retarget-stranger fixture");
                TagLib::PropertyMap props;
                props.insert("TITLE", TagLib::String("Unpositioned Original"));
                props.insert("RATING", TagLib::String("85"));
                props.insert("FMPS_RATING", TagLib::String("0.85"));
                require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                    "Could not write unpositioned original tags");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto unposOrig = readPlainCapture(mediaRoot, unposRel);
            require(!unposOrig.track.has_value(), "Expected unpositioned original capture without track");
            std::int64_t unposIntent = 0;
            std::string unposStrangerTrack;
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto install = take(take(d::CoreStore::open(corePath)).installation());
                const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                    ratingCommand(corePath, unposPath, id("edit"), 87)));
                unposIntent = outcome.ratingTargets.front().id;
                const auto attemptId = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptId,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, unposIntent, {}}, {}}));
                auto stage = scanner::prepareCoreRatingMirror(corePath, unposIntent, attemptId, stageRoot.toStdString());
                require(stage.has_value(), "Could not prepare unpositioned retarget-stranger mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare unpositioned retarget-stranger publication");
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish unpositioned retarget-stranger fixture");

                const auto savedPublished = area + u"/saved-retarget-unpos.flac"_s;
                const auto strangerPath = area + u"/stranger-retarget-unpos.flac"_s;
                QProcess ffmpeg;
                ffmpeg.start(u"ffmpeg"_s, {u"-v"_s, u"error"_s, u"-f"_s, u"lavfi"_s,
                    u"-i"_s, u"sine=frequency=967:sample_rate=48000"_s,
                    u"-t"_s, u"0.35"_s, u"-threads"_s, u"1"_s, u"-c:a"_s, u"flac"_s, strangerPath});
                require(ffmpeg.waitForFinished(10000) && ffmpeg.exitCode() == 0,
                    "Could not create replacement for unpositioned retarget-stranger test");
                {
                    TagLib::FileRef ref(QFile::encodeName(strangerPath).constData(), false);
                    require(!ref.isNull(), "Could not tag unpositioned test replacement disc 3");
                    TagLib::PropertyMap props;
                    props.insert("TITLE", TagLib::String("Unpos Stranger"));
                    props.insert("ALBUM", TagLib::String("Unpos Stranger Album"));
                    props.insert("DISCNUMBER", TagLib::String("3"));
                    props.insert("TRACKNUMBER", TagLib::String("1"));
                    require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                        "Could not save unpositioned test replacement disc 3 tags");
                }
                require(QFile::rename(unposPath, savedPublished) && QFile::rename(strangerPath, unposPath),
                    "Could not swap replacement into unpositioned retarget-stranger path");
                runScannerCapture(*writer, unposPath, unposRel, true);
                const auto strangerD3 = readPlainCapture(mediaRoot, unposRel);
                require(strangerD3.recording != unposOrig.recording && strangerD3.track.has_value(),
                    "Replacement capture did not detach from unpositioned original");
                unposStrangerTrack = *strangerD3.track;
                {
                    TagLib::FileRef ref(QFile::encodeName(unposPath).constData(), false);
                    require(!ref.isNull(), "Could not retag unpositioned test replacement to disc 4");
                    auto props = ref.file()->properties();
                    props.replace("DISCNUMBER", TagLib::StringList("4"));
                    require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                        "Could not save unpositioned test replacement disc 4 tag");
                }
                runScannerCapture(*writer, unposPath, unposRel, true);
                const auto replPlayHeads = take(take(d::CoreStore::open(corePath)).linkHeads(
                    {unposStrangerTrack, "plays-recording", d::EntityTarget{strangerD3.recording}}));
                require(replPlayHeads.heads.ids.size() == 1,
                    "Expected single accepted plays-recording head on unpositioned test replacement track");
                write(*writer, id("edit"), {
                    link(id("link"), install.writerOrigin, unposStrangerTrack, "plays-recording",
                        strangerD3.recording, "retracted", replPlayHeads.heads.ids.front()),
                    link(id("link"), install.writerOrigin, unposStrangerTrack, "plays-recording",
                        unposOrig.recording, "accepted")});
                require(QFile::rename(unposPath, strangerPath) && QFile::rename(savedPublished, unposPath),
                    "Could not restore published inode for unpositioned retarget-stranger test");
                QFile::remove(strangerPath);
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(QTest::qWaitFor([&] {
                    const auto rows = coreSql(profile, generation,
                        "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                        "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                        {std::to_string(unposIntent)});
                    return rows.size() == 1 && rows[0][0] == std::string("12") && rows[0][1] == std::string("1");
                }, 10000), "Unpositioned retarget-stranger bounce recovery did not settle Published (12, 1)");
                waitRatingIdle(runtime);
                const auto recovered = readPlainCapture(mediaRoot, unposRel);
                require(recovered.recording == unposOrig.recording && !recovered.track.has_value(),
                    "Unpositioned original recovery imported a replacement's retargeted track");
                require(take(take(d::CoreStore::open(corePath)).linkHeads(
                    {unposOrig.file, "file-of", d::EntityTarget{unposStrangerTrack}})).state
                        == d::LinkState::Inactive,
                    "Replacement's retargeted track became active on unpositioned original recovery");
                runtime.stop();
            }
        }

        // Recovery must bind restored slot assignments to the authorization-evidence cutoff so a
        // post-authorization alternate capture sharing the same recording MBID (different album and
        // release MBID) cannot supply track or release identities to either a positioned or an
        // unpositioned original, while genuinely pre-authorization multi-disc history is preserved.
        for (const bool rescanBeforeRecovery : {false, true}) {
            const auto stem = std::string(rescanBeforeRecovery ? "postauth-pos-rescan" : "postauth-pos-direct");
            const auto relPath = "sub/" + stem + ".flac";
            const auto targetPath = subDir.filePath(QString::fromStdString(stem + ".flac"));
            const char *sharedRecMbid = rescanBeforeRecovery
                ? "00000000-0000-4000-8000-000000000912"
                : "00000000-0000-4000-8000-000000000911";
            const char *origRelMbid = rescanBeforeRecovery
                ? "00000000-0000-4000-8000-00000000092a"
                : "00000000-0000-4000-8000-00000000091a";
            const char *altRelMbid = rescanBeforeRecovery
                ? "00000000-0000-4000-8000-00000000092b"
                : "00000000-0000-4000-8000-00000000091b";
            media(subDir, QString::fromStdString(stem + ".flac"));
            const auto tagPositioned = [](const QString &filePath, const char *title, const char *album,
                const char *disc, const char *recMbid, const char *relMbid, const char *rating, const char *fmps) {
                TagLib::FileRef ref(QFile::encodeName(filePath).constData(), false);
                require(!ref.isNull(), "Could not open post-auth positioned fixture");
                TagLib::PropertyMap props;
                props.insert("TITLE", TagLib::String(title));
                props.insert("ALBUM", TagLib::String(album));
                props.insert("DISCNUMBER", TagLib::String(disc));
                props.insert("TRACKNUMBER", TagLib::String("1"));
                props.insert("MUSICBRAINZ_TRACKID", TagLib::String(recMbid));
                props.insert("MUSICBRAINZ_ALBUMID", TagLib::String(relMbid));
                if (rating) props.insert("RATING", TagLib::String(rating));
                if (fmps) props.insert("FMPS_RATING", TagLib::String(fmps));
                require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                    "Could not write post-auth positioned tags");
            };
            tagPositioned(targetPath, "PostAuth Original", "Release A", "1", sharedRecMbid, origRelMbid, "85", "0.85");
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto disc1 = capture(corePath, mediaRoot, relPath);
            // Establish genuinely pre-authorization disc 2 history, then return to disc 1 before rating.
            tagPositioned(targetPath, "PostAuth Original", "Release A", "2", sharedRecMbid, origRelMbid, "85", "0.85");
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot, true);
                runtime.stop();
            }
            const auto disc2 = capture(corePath, mediaRoot, relPath);
            require(disc2.capture.recording == disc1.capture.recording
                && disc2.capture.track.has_value() && *disc2.capture.track != *disc1.capture.track,
                "Pre-authorization disc 2 scan did not establish distinct slot");
            tagPositioned(targetPath, "PostAuth Original", "Release A", "1", sharedRecMbid, origRelMbid, "85", "0.85");
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot, true);
                runtime.stop();
            }
            std::int64_t intentId = 0;
            std::string altDisc3Track, altDisc3Edition;
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                    ratingCommand(corePath, targetPath, id("edit"), 87)));
                intentId = outcome.ratingTargets.front().id;
                const auto attemptId = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptId,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot.toStdString());
                require(stage.has_value(), "Could not prepare post-auth positioned mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare post-auth positioned publication");
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish post-auth positioned fixture");

                const auto savedPublished = area + u"/saved-"_s + QString::fromStdString(stem) + u".flac"_s;
                const auto altPath = media(QDir(area), u"alt-"_s + QString::fromStdString(stem) + u".flac"_s);
                tagPositioned(altPath, "PostAuth Alternate", "Release B", "3", sharedRecMbid, altRelMbid, nullptr, nullptr);
                require(QFile::rename(targetPath, savedPublished) && QFile::rename(altPath, targetPath),
                    "Could not swap post-auth alternate FLAC into target path");
                runScannerCapture(*writer, targetPath, relPath, false);
                const auto altCap = capture(corePath, mediaRoot, relPath);
                require(altCap.capture.recording == disc1.capture.recording
                    && altCap.capture.track.has_value()
                    && *altCap.capture.track != *disc1.capture.track
                    && *altCap.capture.track != *disc2.capture.track
                    && altCap.edition != disc1.edition && altCap.edition != disc2.edition,
                    "Post-auth alternate capture did not record distinct disc 3 slot on shared recording");
                altDisc3Track = *altCap.capture.track;
                altDisc3Edition = altCap.edition;

                require(QFile::rename(targetPath, altPath) && QFile::rename(savedPublished, targetPath),
                    "Could not restore published inode for post-auth positioned test");
                QFile::remove(altPath);
                if (rescanBeforeRecovery) {
                    runScannerCapture(*writer, targetPath, relPath, false);
                }
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(QTest::qWaitFor([&] {
                    const auto rows = coreSql(profile, generation,
                        "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                        "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                        {std::to_string(intentId)});
                    return rows.size() == 1 && rows[0][0] == std::string("12") && rows[0][1] == std::string("1");
                }, 10000), "Post-auth positioned recovery did not settle Published (12, 1)");
                waitRatingIdle(runtime);
                require(subDir.entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                    "Post-auth positioned recovery did not retire side directory");
                const auto settledCap = capture(corePath, mediaRoot, relPath);
                require(settledCap.capture.track == disc1.capture.track && settledCap.edition == disc1.edition,
                    "Post-auth positioned recovery did not restore original disc 1 track and release");
                const auto assignmentsContains = [&](const std::string &fileId, const std::string &needle) {
                    const auto rows = coreSql(profile, generation,
                        "SELECT instr(c.assignments, CAST(?2 AS BLOB)) FROM ops_file_capture c "
                        "JOIN identity i ON i.rid=c.file_rid WHERE i.public_id=?1",
                        {fileId, needle});
                    return rows.size() == 1 && rows[0][0].has_value() && *rows[0][0] != "0";
                };
                require(!assignmentsContains(disc1.placement.handle.file, altDisc3Track)
                    && !assignmentsContains(disc1.placement.handle.file, altDisc3Edition),
                    "First recovery retained discarded alternate release B track or edition in assignments");

                // A second ordinary rating (87 -> 91) authorized after recovery must settle (12, 1)
                // without re-importing the discarded alternate release B slot into assignments.
                const auto [secondEditId, secondRatingState] = rateThroughRuntime(runtime, corePath, targetPath, 91);
                require(!secondEditId.empty() && secondRatingState == d::RatingIntentState::Published,
                    "Second ordinary rating after post-auth positioned recovery did not settle Published (12, 1): state="
                        + std::to_string(static_cast<int>(secondRatingState))
                        + " rescanBeforeRecovery=" + std::to_string(rescanBeforeRecovery));
                waitRatingIdle(runtime);
                require(subDir.entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                    "Second ordinary rating after post-auth positioned recovery did not retire side directory");
                require(!assignmentsContains(disc1.placement.handle.file, altDisc3Track)
                    && !assignmentsContains(disc1.placement.handle.file, altDisc3Edition),
                    "Second ordinary rating re-imported discarded alternate release B track or edition into assignments");
                require(take(take(d::CoreStore::open(corePath)).linkHeads(
                    {disc1.placement.handle.file, "file-of", d::EntityTarget{altDisc3Track}})).state
                        == d::LinkState::Inactive,
                    "Second ordinary rating reactivated discarded alternate release B track");

                // Restoring pre-authorization DISCNUMBER=2 must still reuse pre-authorization disc 2 slot.
                tagPositioned(targetPath, "PostAuth Original", "Release A", "2", sharedRecMbid, origRelMbid, "91", "0.91");
                runtime.scan(mediaRoot, true);
                const auto restoredDisc2 = capture(corePath, mediaRoot, relPath);
                require(restoredDisc2.capture.track == disc2.capture.track && restoredDisc2.edition == disc2.edition,
                    "Post-auth cutoff lost genuinely pre-authorization disc 2 track or release");

                // Setting DISCNUMBER=3 must mint a fresh slot and leave the alternate release B slot Inactive (0).
                tagPositioned(targetPath, "PostAuth Original", "Release A", "3", sharedRecMbid, origRelMbid, "91", "0.91");
                runtime.scan(mediaRoot, true);
                const auto freshDisc3 = capture(corePath, mediaRoot, relPath);
                require(freshDisc3.capture.recording == disc1.capture.recording
                    && freshDisc3.capture.track.has_value()
                    && *freshDisc3.capture.track != altDisc3Track
                    && freshDisc3.edition != altDisc3Edition,
                    "Recovery or second rating imported a post-authorization alternate release track or edition on DISCNUMBER=3");
                require(take(take(d::CoreStore::open(corePath)).linkHeads(
                    {disc1.placement.handle.file, "file-of", d::EntityTarget{altDisc3Track}})).state
                        == d::LinkState::Inactive,
                    "Post-authorization alternate disc 3 track did not stay Inactive (0)");
                runtime.stop();
            }
        }

        // Unpositioned original with an intervening post-authorization same-recording disc-3 capture
        // must neither inherit that track at settlement nor import it when later tagged disc 3.
        {
            const auto unposRel = std::string("sub/postauth-unpos.flac");
            const auto unposPath = subDir.filePath(u"postauth-unpos.flac"_s);
            const char *unposRecMbid = "00000000-0000-4000-8000-000000000931";
            media(subDir, u"postauth-unpos.flac"_s);
            {
                TagLib::FileRef ref(QFile::encodeName(unposPath).constData(), false);
                require(!ref.isNull(), "Could not open post-auth unpositioned fixture");
                TagLib::PropertyMap props;
                props.insert("TITLE", TagLib::String("PostAuth Unpositioned"));
                props.insert("MUSICBRAINZ_TRACKID", TagLib::String(unposRecMbid));
                props.insert("RATING", TagLib::String("85"));
                props.insert("FMPS_RATING", TagLib::String("0.85"));
                require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                    "Could not write post-auth unpositioned tags");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto unposOrig = readPlainCapture(mediaRoot, unposRel);
            require(!unposOrig.track.has_value(), "Expected unpositioned capture before post-auth test");
            std::int64_t unposIntent = 0;
            std::string altUnposTrack, altUnposEdition;
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                    ratingCommand(corePath, unposPath, id("edit"), 87)));
                unposIntent = outcome.ratingTargets.front().id;
                const auto attemptId = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptId,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, unposIntent, {}}, {}}));
                auto stage = scanner::prepareCoreRatingMirror(corePath, unposIntent, attemptId, stageRoot.toStdString());
                require(stage.has_value(), "Could not prepare post-auth unpositioned mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare post-auth unpositioned publication");
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish post-auth unpositioned fixture");

                const auto savedPublished = area + u"/saved-postauth-unpos.flac"_s;
                const auto altPath = media(QDir(area), u"alt-postauth-unpos.flac"_s);
                {
                    TagLib::FileRef ref(QFile::encodeName(altPath).constData(), false);
                    require(!ref.isNull(), "Could not open alternate FLAC for unpositioned post-auth test");
                    TagLib::PropertyMap props;
                    props.insert("TITLE", TagLib::String("PostAuth Unpos Alternate"));
                    props.insert("ALBUM", TagLib::String("PostAuth Unpos Release B"));
                    props.insert("DISCNUMBER", TagLib::String("3"));
                    props.insert("TRACKNUMBER", TagLib::String("1"));
                    props.insert("MUSICBRAINZ_TRACKID", TagLib::String(unposRecMbid));
                    props.insert("MUSICBRAINZ_ALBUMID", TagLib::String("00000000-0000-4000-8000-00000000093b"));
                    require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                        "Could not write alternate tags for unpositioned post-auth test");
                }
                require(QFile::rename(unposPath, savedPublished) && QFile::rename(altPath, unposPath),
                    "Could not swap alternate into unpositioned post-auth path");
                runScannerCapture(*writer, unposPath, unposRel, false);
                const auto altCap = capture(corePath, mediaRoot, unposRel);
                require(altCap.capture.recording == unposOrig.recording && altCap.capture.track.has_value(),
                    "Alternate capture did not record post-auth track on unpositioned original recording");
                altUnposTrack = *altCap.capture.track;
                altUnposEdition = altCap.edition;

                require(QFile::rename(unposPath, altPath) && QFile::rename(savedPublished, unposPath),
                    "Could not restore published unpositioned inode");
                QFile::remove(altPath);
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(QTest::qWaitFor([&] {
                    const auto rows = coreSql(profile, generation,
                        "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                        "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                        {std::to_string(unposIntent)});
                    return rows.size() == 1 && rows[0][0] == std::string("12") && rows[0][1] == std::string("1");
                }, 10000), "Post-auth unpositioned recovery did not settle Published (12, 1)");
                waitRatingIdle(runtime);
                const auto recovered = readPlainCapture(mediaRoot, unposRel);
                require(recovered.recording == unposOrig.recording && !recovered.track.has_value(),
                    "Unpositioned recovery inherited post-authorization alternate track");
                require(take(take(d::CoreStore::open(corePath)).linkHeads(
                    {unposOrig.file, "file-of", d::EntityTarget{altUnposTrack}})).state
                        == d::LinkState::Inactive,
                    "Post-authorization alternate track remained active after unpositioned recovery");

                // A second ordinary rating (87 -> 91) on the unpositioned original must settle (12, 1),
                // retire side/, keep ops_file_capture.track NULL, and never import the discarded track.
                const auto [secondUnposEdit, secondUnposState] = rateThroughRuntime(runtime, corePath, unposPath, 91);
                require(!secondUnposEdit.empty() && secondUnposState == d::RatingIntentState::Published,
                    "Second ordinary rating on recovered unpositioned original stalled instead of settling Published (12, 1)");
                waitRatingIdle(runtime);
                require(subDir.entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                    "Second ordinary rating on recovered unpositioned original left side directory behind");
                {
                    TagLib::FileRef ref(QFile::encodeName(unposPath).constData(), false);
                    require(!ref.isNull() && ref.file()->properties().value("RATING") == TagLib::StringList("91"),
                        "Second ordinary rating on recovered unpositioned original did not write RATING=91");
                }
                const auto afterSecondUnpos = readPlainCapture(mediaRoot, unposRel);
                require(afterSecondUnpos.recording == unposOrig.recording && !afterSecondUnpos.track.has_value(),
                    "Second ordinary rating on recovered unpositioned original imported a track slot");
                {
                    const auto rows = coreSql(profile, generation,
                        "SELECT instr(c.assignments, CAST(?2 AS BLOB)), instr(c.assignments, CAST(?3 AS BLOB)) "
                        "FROM ops_file_capture c JOIN identity i ON i.rid=c.file_rid WHERE i.public_id=?1",
                        {unposOrig.file, altUnposTrack, altUnposEdition});
                    require(rows.size() == 1 && rows[0][0] == std::string("0") && rows[0][1] == std::string("0"),
                        "Second ordinary rating on recovered unpositioned original imported discarded alternate slot");
                }
                require(take(take(d::CoreStore::open(corePath)).linkHeads(
                    {unposOrig.file, "file-of", d::EntityTarget{altUnposTrack}})).state
                        == d::LinkState::Inactive,
                    "Second ordinary rating on recovered unpositioned original reactivated alternate track");

                // Tagging the restored unpositioned original with disc 3, track 1 must mint a fresh slot.
                {
                    TagLib::FileRef ref(QFile::encodeName(unposPath).constData(), false);
                    require(!ref.isNull(), "Could not tag restored unpositioned original with disc 3");
                    auto props = ref.file()->properties();
                    props.replace("ALBUM", TagLib::StringList("Original Album A"));
                    props.replace("DISCNUMBER", TagLib::StringList("3"));
                    props.replace("TRACKNUMBER", TagLib::StringList("1"));
                    props.replace("MUSICBRAINZ_ALBUMID", TagLib::StringList("00000000-0000-4000-8000-00000000093a"));
                    require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                        "Could not save disc 3 tags on restored unpositioned original");
                }
                runtime.scan(mediaRoot, true);
                const auto taggedDisc3 = capture(corePath, mediaRoot, unposRel);
                require(taggedDisc3.capture.recording == unposOrig.recording
                    && taggedDisc3.capture.track.has_value()
                    && *taggedDisc3.capture.track != altUnposTrack
                    && taggedDisc3.edition != altUnposEdition,
                    "Tagging restored unpositioned original with disc 3 imported post-authorization alternate slot");
                require(take(take(d::CoreStore::open(corePath)).linkHeads(
                    {unposOrig.file, "file-of", d::EntityTarget{altUnposTrack}})).state
                        == d::LinkState::Inactive,
                    "Post-authorization alternate track became active after tagging restored unpositioned original");
                runtime.stop();
            }
        }

        // Proofless scanner capture after scan-root inode replacement must clear stale root_inode and whole digest.
        {
            const auto prooflessRoot = area + u"/proofless-root"_s;
            const auto prooflessSub = prooflessRoot + u"/sub"_s;
            require(QDir().mkpath(prooflessSub), "Missing proofless-root fixture directory");
            const auto prooflessFile = media(QDir(prooflessSub), u"steady.flac"_s);
            retag(prooflessFile, "Proofless Root Track", "1", {});
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(prooflessRoot, false, false, true);
                runtime.stop();
            }
            const auto oldCap = capture(corePath, prooflessRoot, "sub/steady.flac");
            struct stat oldRootStat {}, newRootStat {};
            require(lstat(QFile::encodeName(prooflessRoot).constData(), &oldRootStat) == 0,
                "Missing initial proofless root stat");
            const auto queryProof = [&] {
                return coreSql(profile, generation,
                    "SELECT w.root_inode, w.whole, w.version, c.version FROM ops_binding_content w "
                    "JOIN ops_file_capture c USING(file_rid) JOIN identity i ON i.rid=w.file_rid "
                    "WHERE i.public_id=?1", {oldCap.placement.handle.file});
            };
            const auto pre = queryProof();
            require(pre.size() == 1 && pre[0][0] == std::to_string(oldRootStat.st_ino) && pre[0][1].has_value(),
                "Initial proofless-root fixture lacked content proof");
            const auto leafBefore = scanPathWitness(prooflessFile.toStdString());
            const auto previousRoot = prooflessRoot + u"-previous"_s;
            require(QDir().rename(prooflessRoot, previousRoot) && QDir().mkdir(prooflessRoot)
                && QDir().rename(previousRoot + u"/sub"_s, prooflessSub),
                "Could not replace proofless scan root directory");
            require(lstat(QFile::encodeName(prooflessRoot).constData(), &newRootStat) == 0
                && newRootStat.st_ino != oldRootStat.st_ino, "Replacement root kept old inode");
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto liveWitness = scanPathWitness(prooflessFile.toStdString()).value();
                const auto scan = take(submit<d::CoreCommandOutcome>(*writer,
                    d::CoreCommand{id("edit"), d::BeginFileScan{prooflessRoot.toStdString()}, {}}));
                const auto placed = take(submit<d::CoreCommandOutcome>(*writer,
                    d::CoreCommand{id("edit"), d::UpdateFilePlacements{*scan.fileScan,
                        {{"sub/steady.flac", oldCap.placement.handle.version, liveWitness.signature, true}}}, {}}));
                Track track;
                MetadataBlob::FullMetadata meta;
                require(TagReader().readObserved(prooflessFile.toStdString(), liveWitness.signature, track, meta)
                    == liveWitness, "Could not read tags for proofless root capture");
                const auto encoded = MetadataBlob::encode(meta);
                track.fullMetadataBlob = encoded.data;
                track.fullMetadataRawSize = encoded.rawSize;
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{id("edit"),
                    d::CompleteFileCapture{{*scan.fileScan, "sub/steady.flac", placed.filePlacements.front(),
                        liveWitness.signature}, liveWitness, muzaiten::scanner::fileTagCaptureFromTrack(track), {}}, {}}));
            }
            const auto post = queryProof();
            require(post.size() == 1 && !post[0][0].has_value() && !post[0][1].has_value()
                && post[0][2] == post[0][3] && std::stoll(*post[0][2]) > std::stoll(*pre[0][2])
                && scanPathWitness(prooflessFile.toStdString()) == leafBefore,
                "Proofless capture after root replacement retained stale root_inode or whole digest");
        }

        // Negative control: independent replacement scanned before recovery must NOT advance ops_binding_source.
        {
            const auto srcPath = media(subDir, u"race-ext-a.flac"_s);
            retag(srcPath, "Race Independent Track", "1", {});
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto orig = capture(corePath, mediaRoot, "sub/race-ext-a.flac");
            const auto dstPath = subDir.filePath(u"race-ext-b.flac"_s);
            require(QFile::rename(srcPath, dstPath), "Could not move independent-replacement race fixture");
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto movedCap = capture(corePath, mediaRoot, "sub/race-ext-b.flac");
            const auto preSourceHex = digest(dstPath).toHex().toStdString();
            std::int64_t intentId = 0;
            std::string backupPath;
            QByteArray replacementDigest;
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto editId = id("edit");
                const auto outcome = take(submit<d::CoreCommandOutcome>(*writer, ratingCommand(corePath, dstPath, editId, 88)));
                intentId = outcome.ratingTargets.front().id;
                const auto attemptId = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptId,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot.toStdString());
                require(stage.has_value(), "Could not prepare independent-replacement mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare independent-replacement publication");
                backupPath = pub->originalBackupPath();
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish independent-replacement fixture");
                const auto extFile = media(QDir(area), u"race-independent-replacement.flac"_s);
                retag(extFile, "Completely Different Song", "9", {});
                replacementDigest = digest(extFile);
                require(std::rename(QFile::encodeName(extFile).constData(), QFile::encodeName(dstPath).constData()) == 0,
                    "Could not install independent replacement");
                runScannerCapture(*writer, dstPath, "sub/race-ext-b.flac", true);
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(QTest::qWaitFor([&] {
                    const auto rows = coreSql(profile, generation,
                        "SELECT disposition FROM ops_rating_intent WHERE intent=?1", {std::to_string(intentId)});
                    return rows.size() == 1 && rows[0][0] == std::string("15");
                }, 10000), "Independent replacement before recovery did not settle ExternalConflict");
                waitRatingIdle(runtime);
                runtime.stop();
            }
            const auto srcRows = coreSql(profile, generation,
                "SELECT s.digest FROM identity i JOIN ops_binding_source s ON s.file_rid=i.rid WHERE i.public_id=?1",
                {movedCap.placement.handle.file});
            require(!srcRows.empty() && std::ranges::all_of(srcRows, [&](const auto &r) {
                return r[0] == preSourceHex;
            }) && digest(dstPath) == replacementDigest,
                "Independent replacement wrongly advanced ops_binding_source or altered replacement file");
            if (!backupPath.empty()) unlink(backupPath.c_str());
            for (const auto &side : subDir.entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden))
                QDir(subDir.filePath(side)).removeRecursively();
        }
    }

    // Negative control: genuine multi-edition conflict on a non-inherited file must still be rejected.
    {
        auto writer = open(path, d::DomainOpen::ExistingPair);
        const auto install = take(take(d::CoreStore::open(corePath)).installation());
        const auto secondRelease = id("release"), secondTrack = id("track"), secondRecording = id("recording");
        auto trackObj = object({{"id", text(secondTrack)}, {"position", number(1)}});
        auto medium = object({{"position", number(1)}, {"tracks", arrayOf(std::move(trackObj))}});
        write(*writer, "plain-multi-edition-conflict", {
            record(m::RecordKind::Recording, secondRecording, {{"title", text("Plain Conflict Track")}}),
            record(m::RecordKind::Release, secondRelease, {{"title", text("Competing Edition")},
                {"media", arrayOf(std::move(medium))}}),
            link(id("link"), install.writerOrigin, initialPlain.capture.recording, "same-as", secondRecording),
            link(id("link"), install.writerOrigin, secondTrack, "plays-recording", secondRecording),
            link(id("link"), install.writerOrigin, initialPlain.placement.handle.file, "file-of", secondTrack)});
        require(!take(take(d::CoreStore::open(corePath)).ratingSelection(plain.toStdString())).has_value(),
            "Genuine multi-edition conflict on non-inherited file was not rejected");
    }
    std::cout << "Moved rated file tracking, ungrouped/MBID-grouped move rating, and multi-edition negative control passed\n";
}

d::CoreCommand bindingCommand(const d::CorePath &path, const QString &root, std::string name)
{
    const auto core = take(d::CoreStore::open(path));
    const auto cut = take(core.installation());
    return {std::move(name), d::ApplyFileBindings{cut.localGeneration, take(core.committedWriteStamp()), 27,
        {root.toStdString()}, true, true, true, true, 64}, cut.frontier};
}

int dropBinding(const char *generationId, const char *root)
{
    const auto profile = StoreGeneration::select();
    const auto generation = take(d::GenerationId::parse(generationId));
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    auto writer = open(path, d::DomainOpen::ExistingPair);
    auto command = bindingCommand(path.corePath(), QString::fromUtf8(root), "recover-binding-command");
    dropBindingAck = true;
    take(submit<d::CoreCommandOutcome>(*writer, std::move(command)));
    throw std::runtime_error("Binding unexpectedly acknowledged after injected process loss");
}

void checkBindingCommit(muzaiten::test::ProcessCoordinator &owner, const d::HistoryPath &path,
    const QString &root, const std::string &recording)
{
    const auto &corePath = path.corePath();
    auto stale = bindingCommand(corePath, root, "binding-stale-private-cut");
    write(*owner, "advance-private-cut", {});
    const auto refused = submit<d::CoreCommandOutcome>(*owner, std::move(stale));
    require(!refused && refused.error().code == d::CoreErrorCode::StaleRevision,
        "A binding command accepted a stale private cut at the same Core frontier");
    take(await<d::CoreResult<d::PairedCut>>([&](auto reply) {
        take(owner->readPair({}, {}, std::move(reply)));
    }));
    const auto command = bindingCommand(corePath, root, "recover-binding-command");
    denyBindingCommit = true;
    const auto initial = owner->sourceIndex();
    const auto rollback = submit<d::CoreCommandOutcome>(*owner, command);
    require(!rollback && rollback.error().code == d::CoreErrorCode::Storage && !denyBindingCommit
        && owner->sourceIndex() == initial, "A refused binding transaction published an alternative source");
    const auto generation = [&] {
        const auto reader = take(d::CoreStore::open(corePath));
        require(take(reader.canonical(d::AliasRelation::SameAs, recording)).members.size() == 1,
            "A noncommitted binding revision appeared in the normal Core view");
        return take(reader.installation()).localGeneration;
    }();
    owner.reset();
    QProcess process;
    process.start(QCoreApplication::applicationFilePath(),
        {u"--drop-binding-ack"_s, QString::fromStdString(generation), root});
    require(process.waitForFinished(20000) && process.exitStatus() == QProcess::CrashExit
        && process.readAllStandardOutput().contains("Binding committed before acknowledgement"),
        "The binding receipt did not reach its recorded lost-ack boundary");
    owner = open(path, d::DomainOpen::ExistingPair);
    const auto replay = take(submit<d::CoreCommandOutcome>(*owner, command));
    const auto repeated = take(submit<d::CoreCommandOutcome>(*owner, command));
    require(replay.replayed && replay.bindings && replay.bindings->additions == 3 && replay.revisions.size() == 3
        && repeated.bindings == replay.bindings && repeated.revisions == replay.revisions,
        "Lost acknowledgement did not return the original revision IDs and effect counts");
    std::cout << "Binding stale cut, refused commit and process-loss receipt qualified\n";
}

class MediaWrites {
public:
    explicit MediaWrites(const QString &root) : descriptor(inotify_init1(IN_NONBLOCK | IN_CLOEXEC))
    {
        require(descriptor >= 0, "Cannot monitor private media opens");
        require(inotify_add_watch(descriptor, QFile::encodeName(root).constData(), IN_CLOSE_WRITE) >= 0,
            "Cannot monitor the private source directory");
    }
    ~MediaWrites() { close(descriptor); }
    MediaWrites(const MediaWrites &) = delete;
    MediaWrites &operator=(const MediaWrites &) = delete;

    void requireQuiet() const
    {
        std::array<char, 4096> events;
        require(read(descriptor, events.data(), events.size()) == -1 && errno == EAGAIN,
            "The binding runtime closed an audio file opened for writing");
    }

    void recordFixtureWrite() const
    {
        std::array<char, 4096> events;
        while (read(descriptor, events.data(), events.size()) > 0) {}
    }

private:
    int descriptor;
};

int qualifyBindings(const char *bridge)
{
    QTemporaryDir scratch;
    require(scratch.isValid() && qputenv("MUZAITEN_STATE_ROOT", scratch.filePath(u"profile"_s).toUtf8()),
        "Missing isolated binding profile");
    const auto profile = StoreGeneration::select();
    const auto generation = d::GenerationId::mint();
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    const auto &corePath = path.corePath();
    auto owner = open(path, d::DomainOpen::InitializePair);
    const auto origin = take(take(d::CoreStore::open(corePath)).installation()).writerOrigin;
    owner.reset();
    require(QDir(scratch.path()).mkdir(u"music"_s), "Missing private binding audio root");
    const QDir album(scratch.filePath(u"music"_s));
    const auto a = media(album, u"a.flac"_s), b = media(album, u"b.flac"_s), c = media(album, u"c.flac"_s);
    retag(c, "Third", "3", beforeCode);
    retag(a, "First", "1", beforeCode);
    retag(b, "Second", "2", beforeCode);
    const auto firstDigest = digest(a);
    const MediaWrites writes(album.path());
    const auto identifier = recordingKey(beforeCode);
    const auto derived = m::TypeId::forAuthorityRecord(identifier).format();
    const auto imported = id("origin");
    Captured first, second, third;
    {
        ScanRuntime runtime(profile, generation);
        setting(runtime, u"core.binding.file-tag-identifiers/1"_s, u"false"_s);
        require(runtime.scan(album.path(), false, false, true).enumerated == 3,
            "The selected scanner did not enumerate the complete bucket");
        first = capture(corePath, album.path(), "a.flac");
        second = capture(corePath, album.path(), "b.flac");
        third = capture(corePath, album.path(), "c.flac");
        auto core = take(d::CoreStore::open(corePath));
        require(!take(core.find(derived)) && take(core.linkHeads({first.capture.recording, "identified-by",
            d::LiteralTarget{identifier}})).state == d::LinkState::Inactive,
            "Disabled tag policy exposed an identifier or minted authority");
        setting(runtime, u"core.binding.file-tag-identifiers/1"_s, u"true"_s);
        setting(runtime, u"core.binding.changeLimit"_s, u"1"_s);
        runtime.scan(album.path());
        {
            const auto cut = take(d::CoreStore::open(corePath));
            for (const auto *file : {&first, &second, &third}) {
                require(take(cut.linkHeads({file->capture.recording, "identified-by",
                    d::LiteralTarget{identifier}})).state == d::LinkState::Inactive, "Over-budget tag policy wrote a subset");
            }
        }
        require(runtime.notices.contains(u"File binding change limit exceeded"_s),
            "The breaker did not explain the withheld plan: " + runtime.notices.join(u" / "_s).toStdString());
        runtime.stop();
    }
    owner = open(path, d::DomainOpen::ExistingPair);
    auto selected = bindingCommand(corePath, album.path(), "operator-selected-one-identifier");
    auto &plan = std::get<d::ApplyFileBindings>(selected.body);
    plan.changeLimit = 1;
    plan.selection = d::ApplyFileBindings::Selection{{second.capture.recording + ' ' + identifier}, {}};
    const auto applied = take(submit<d::CoreCommandOutcome>(*owner, selected));
    const auto replay = take(submit<d::CoreCommandOutcome>(*owner, selected));
    require(applied.bindings && applied.bindings->pending && applied.bindings->additions == 1
        && replay.replayed && applied.revisions == replay.revisions,
        "An explicit below-budget selection did not settle independently of the withheld plan");
    {
        const auto core = take(d::CoreStore::open(corePath));
        require(take(core.linkHeads({second.capture.recording, "identified-by", d::LiteralTarget{identifier}})).state
                == d::LinkState::Accepted
            && take(core.linkHeads({first.capture.recording, "identified-by", d::LiteralTarget{identifier}})).state
                == d::LinkState::Inactive,
            "The selection authorized an unselected identifier");
    }
    owner.reset();
    {
        ScanRuntime runtime(profile, generation);
        setting(runtime, u"core.binding.changeLimit"_s, u"64"_s);
        require(runtime.scan(album.path()).indexed == 0, "Enabling the policy reread unchanged files");
        for (const auto *file : {&first, &second, &third}) {
            auto view = take(d::CoreStore::open(corePath));
            require(take(view.linkHeads({file->capture.recording, "identified-by", d::LiteralTarget{identifier}})).state
                == d::LinkState::Accepted, "Normal typed capture did not establish its own identifier");
            require(take(view.canonical(d::AliasRelation::SameAs, file->capture.recording)).members.size() == 1,
                "Tag-only holds merged without authority");
        }
        require(QDir(scratch.path()).mkdir(u"unrelated"_s), "Missing unrelated source root");
        const QDir other(scratch.filePath(u"unrelated"_s));
        const auto otherMedia = media(other, u"elsewhere.flac"_s);
        retag(otherMedia, "Independent", "1", afterCode);
        runtime.scan(other.path(), false, false, true);
        require(QDir().rename(other.path(), scratch.filePath(u"detached"_s)), "Could not detach unrelated synthetic root");
        runtime.stop();
    }
    owner = open(path, d::DomainOpen::ExistingPair);
    const auto listen = id("listen");
    const auto playback = take(submit<d::NativeListenOutcome>(*owner, d::ListenCommand{listen, first.capture.recording,
        m::encodeRecord(object({{"utc", number(1770012345000)}, {"precision", text("millisecond")}, {"anchor", text("start")}})),
        m::encodeRecord(object({{"file", text(first.placement.handle.file)}})), {}}));
    write(*owner, "independent-authority", authority(identifier, derived, imported, 150));
    owner.reset();
    {
        ScanRuntime runtime(profile, generation);
        runtime.scan(album.path());
        require(take(take(d::CoreStore::open(corePath)).canonical(d::AliasRelation::SameAs,
            first.capture.recording)).members.size() == 1, "An untrusted authority grouped the runtime bucket");
        runtime.stop();
    }
    owner = open(path, d::DomainOpen::ExistingPair);
    take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{"trust-fixture", d::SetOriginTrust{imported, d::UserTrust::Grant}, {}}));
    checkBindingCommit(owner, path, album.path(), first.capture.recording);
    // The isolated receipt caller deliberately selects the main root. The
    // runtime also knows a configured, disconnected root with a different key.
    take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{"revoke-fixture", d::SetOriginTrust{imported, d::UserTrust::Revoke}, {}}));
    owner.reset();
    {
        ScanRuntime runtime(profile, generation);
        runtime.scan(album.path());
        require(take(take(d::CoreStore::open(corePath)).canonical(d::AliasRelation::SameAs,
            first.capture.recording)).members.size() == 1, "Revoked trust retained the owned grouping");
        setting(runtime, u"core.binding.recording-mbid-bucket/1"_s, u"false"_s);
        runtime.stop();
    }
    owner = open(path, d::DomainOpen::ExistingPair);
    take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{"regrant-fixture", d::SetOriginTrust{imported, d::UserTrust::Grant}, {}}));
    owner.reset();
    {
        ScanRuntime runtime(profile, generation);
        require(runtime.scan(album.path()).indexed == 0, "Independent trust admission required new tag reads");
        require(take(take(d::CoreStore::open(corePath)).canonical(d::AliasRelation::SameAs,
            first.capture.recording)).members.size() == 1, "Disabled recording policy applied an automatic group");
        setting(runtime, u"core.binding.recording-mbid-bucket/1"_s, u"true"_s);
        runtime.scan(album.path());
        const auto core = take(d::CoreStore::open(corePath));
        const auto group = take(core.canonical(d::AliasRelation::SameAs, first.capture.recording));
        require(group.canonical == derived && group.members.size() == 4,
            "Normal scanner did not commit the complete independently qualified recording bucket");
        const std::array<std::string, 1> namespaces{"musicbrainz-recording"};
        const auto preferred = take(core.preferredIdentifier(first.capture.recording, namespaces, {}));
        require(preferred.canonical == derived && preferred.handle == identifier && preferred.verified, "Normal preferred handle lost authority qualification");
        const auto queries = bindingStatements.load();
        const auto steps = bindingVmSteps.load();
        require(runtime.scan(album.path()).indexed == 0, "An unchanged scan repeated tag reading");
        std::cout << "Stable binding SQL statements " << bindingStatements.load() - queries
            << ", VM steps " << bindingVmSteps.load() - steps << '\n';
        setting(runtime, u"core.binding.local-move/1"_s, u"false"_s);
        runtime.stop();
    }

    const auto independentSlot = id("link");
    const d::LinkKey formerRecording{first.placement.handle.file, "file-of", d::EntityTarget{first.capture.recording}};
    const d::LinkKey formerSlot{first.placement.handle.file, "file-of", d::EntityTarget{*first.capture.track}};
    owner = open(path, d::DomainOpen::ExistingPair);
    write(*owner, "independent-original-slot", {link(independentSlot, origin, formerSlot.from, "file-of",
        *first.capture.track)});
    owner.reset();

    std::cout << "Qualifying a normal rename while the selected runtime is stopped" << std::endl;
    const auto moved = album.filePath(u"moved.flac"_s);
    require(QFile::rename(a, moved), "Could not move private media with the runtime stopped");
    writes.requireQuiet();
    retag(c, "Third", "3", {});
    writes.recordFixtureWrite();
    {
        ScanRuntime runtime(profile, generation);
        runtime.scan(album.path());
        expect(lookup(runtime.caller, localWindow(first, second), {}, {}).decisions, 0,
            rt::SourceReason::Unavailable, "");
        setting(runtime, u"core.binding.local-move/1"_s, u"true"_s);
        runtime.scan(album.path());
        const auto other = capture(corePath, album.path(), "moved.flac");
        require(other.placement.handle.file != first.placement.handle.file && other.capture.recording != first.capture.recording,
            "Move reused an original assigned identity");
        const auto window = localWindow(first, second);
        const auto decided = lookup(runtime.caller, window, {}, {}).decisions;
        expect(decided, 0, rt::SourceReason::LocalAlternative, other.placement.handle.file);
        expect(decided, 1, rt::SourceReason::LocalAlternative, other.placement.handle.file);
        expect(decided, 2, rt::SourceReason::Original, second.placement.handle.file);
        const auto core = take(d::CoreStore::open(corePath));
        const auto supported = take(core.linkHeads(formerSlot));
        require(take(core.linkHeads(formerRecording)).state == d::LinkState::Inactive
            && supported.state == d::LinkState::Accepted && supported.heads.ids.size() == 2,
            "A verified move did not distinguish scanner-owned membership from independent slot support");
        require(take(core.canonical(d::AliasRelation::SameAs, third.capture.recording)).members.size() == 1
            && take(core.linkHeads({third.capture.recording, "identified-by", d::LiteralTarget{identifier}})).state
                == d::LinkState::Inactive, "A completed tag removal retained earlier owned decisions");
        require(take(core.find(first.placement.handle.file)).has_value()
            && take(core.find(first.capture.evidence)).has_value(), "Move discarded the original file observation");
        std::cout << "Edition-pinned replacement appeared after the rule was enabled" << std::endl;
        require(digest(moved) == firstDigest, "The normal binding scanner wrote the synthetic media");
        const auto history = take(d::HistoryStore::open(path));
        require(take(history.find(listen)).has_value() && take(history.listens(playback.history, 5)).records.size() == 1,
            "Binding or source replacement changed the original listen");
        runtime.stop();
    }
    {
        ScanRuntime reopened(profile, generation);
        const auto other = capture(corePath, album.path(), "moved.flac");
        expect(lookup(reopened.caller, localWindow(first, second), {}, {}).decisions, 1,
            rt::SourceReason::LocalAlternative, other.placement.handle.file);
        reopened.stop();
    }
    owner = open(path, d::DomainOpen::ExistingPair);
    write(*owner, "withdraw-independent-original-slot", {link(id("link"), origin, formerSlot.from, "file-of",
        *first.capture.track, "retracted", independentSlot)});
    owner.reset();
    {
        ScanRuntime returned(profile, generation);
        require(QTest::qWaitFor([&] {
            const auto core = take(d::CoreStore::open(corePath));
            return take(core.linkHeads(formerSlot)).state == d::LinkState::Inactive;
        }, 5000), "The qualified move did not settle after independent slot withdrawal");
        require(QFile::rename(moved, a), "Could not return the original synthetic path");
        returned.scan(album.path());
        const auto original = capture(corePath, album.path(), "a.flac");
        require(original.placement.handle.file == first.placement.handle.file
            && original.capture.evidence == first.capture.evidence && digest(a) == firstDigest,
            "An affirmative same-tag return changed the original capture or media");
        const auto pinned = localWindow(first, second);
        expect(lookup(returned.caller, pinned, {}, {}).decisions, 0, rt::SourceReason::Unavailable, "");
        auto unpinned = pinned;
        unpinned[0]->pinnedRelease.reset();
        unpinned[0]->original->target = first.capture.recording;
        expect(lookup(returned.caller, unpinned, {}, {}).decisions, 0,
            rt::SourceReason::Original, first.placement.handle.file);
        returned.stop();
    }
    require(!origin.empty(), "Selected generation lost its original writer identity");
    qualifyRestoration(profile, QDir(scratch.path()), album, generation, path, second, first.capture.recording, playback, bridge,
        [&] { writes.requireQuiet(); });
    qualifyMovedAndRatedBindings(QDir(scratch.path()));
    std::cout << "Runtime file identifiers, complete bucket, edition-pinned move and original listen qualified\n";
    return 0;
}

int qualifyBindingBacklog()
{
    QTemporaryDir scratch;
    require(scratch.isValid() && qputenv("MUZAITEN_STATE_ROOT", scratch.filePath(u"profile"_s).toUtf8()),
        "Missing isolated backlog profile");
    const auto profile = StoreGeneration::select();
    const auto generation = d::GenerationId::mint();
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    auto owner = open(path, d::DomainOpen::InitializePair);
    owner.reset();
    require(QDir(scratch.path()).mkdir(u"library"_s), "Missing backlog media root");
    const QDir library(scratch.filePath(u"library"_s));
    const auto templateFile = media(QDir(scratch.path()), u"template.flac"_s);
    const auto file = [&](int n) { return library.filePath(QString::number(n) + u".flac"_s); };
    const auto code = [](int n) {
        return QByteArray("12345678-0000-4000-8000-") + QByteArray::number(n, 16).rightJustified(12, '0');
    };
    const auto append = [&](int n) {
        const auto target = file(n);
        require(QFile::copy(templateFile, target), "Cannot copy generated backlog media");
        retag(target, "Backlog", "1", code(n));
    };
    const auto identifierState = [&](int n, const QByteArray &tag) {
        const auto captureId = capture(path.corePath(), library.path(), std::to_string(n) + ".flac").capture.recording;
        auto core = take(d::CoreStore::open(path.corePath()));
        return take(core.linkHeads({captureId, "identified-by", d::LiteralTarget{recordingKey(tag)}})).state;
    };
    {
        ScanRuntime seed(profile, generation);
        setting(seed, u"core.binding.changeLimit"_s, u"128"_s);
        for (int start = 0; start < 132; start += 12) {
            for (int i = start; i < start + 12; ++i) append(i);
            seed.scan(library.path());
            require(identifierState(start + 11, code(start + 11)) == d::LinkState::Accepted,
                "Small seeding batch did not settle via the selected scanner");
        }
        seed.stop();
    }
    const auto trustedFile = capture(path.corePath(), library.path(), "131.flac");
    const auto key = recordingKey(code(131));
    const auto derived = m::TypeId::forAuthorityRecord(key).format();
    const auto imported = id("origin");
    owner = open(path, d::DomainOpen::ExistingPair);
    write(*owner, "backlog-authority", authority(key, derived, imported, 150));
    take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{
        "backlog-trust", d::SetOriginTrust{imported, d::UserTrust::Grant}, {}}));
    owner.reset();
    const auto started = std::chrono::steady_clock::now();
    ScanRuntime reconcile(profile, generation);
    setting(reconcile, u"core.binding.changeLimit"_s, u"64"_s);
    append(132);
    retag(file(0), "A changed backlog member", "1", code(2000));
    stamp(file(0), 851000000);
    const auto queries = bindingStatements.load();
    const auto steps = bindingVmSteps.load();
    reconcile.scan(library.path());
    require(identifierState(132, code(132)) == d::LinkState::Accepted,
        "More than 128 reevaluations starved a below-budget new file identifier");
    require(identifierState(0, code(0)) == d::LinkState::Inactive
        && identifierState(0, code(2000)) == d::LinkState::Accepted,
        "A backlog reevaluation did not settle a verified replacement of an earlier key");
    require(identifierState(1, code(1)) == d::LinkState::Accepted,
        "A backlog reevaluation disturbed an unrelated settled identifier");
    const auto core = take(d::CoreStore::open(path.corePath()));
    const auto qualified = take(core.canonical(d::AliasRelation::SameAs, trustedFile.capture.recording));
    require(qualified.canonical == derived && qualified.members.size() == 2,
        "No-effect reevaluations starved an independently qualified recording group");
    std::cout << "Binding backlog SQL statements " << bindingStatements.load() - queries
              << ", VM steps " << bindingVmSteps.load() - steps << ", ms "
              << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count() << '\n';
    const auto runs = bindingRuns.load();
    setting(reconcile, u"core.binding.changeLimit"_s, u"64"_s);
    require(reconcile.scan(library.path()).indexed == 0 && bindingRuns.load() == runs,
        "An unchanged rescan or repeated policy notification minted another binding receipt");
    reconcile.stop();
    return 0;
}

int qualifyBindingRootCoverage()
{
    QTemporaryDir scratch;
    require(scratch.isValid() && qputenv("MUZAITEN_STATE_ROOT", scratch.filePath(u"profile"_s).toUtf8()),
        "Missing private root coverage profile");
    const auto profile = StoreGeneration::select();
    const auto generation = d::GenerationId::mint();
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    auto owner = open(path, d::DomainOpen::InitializePair);
    owner.reset();
    QDir root(scratch.path());
    require(root.mkdir(u"a"_s) && root.mkdir(u"b"_s), "Missing separate synthetic roots");
    const QDir a(root.filePath(u"a"_s)), b(root.filePath(u"b"_s));
    retag(media(a, u"one.flac"_s), "First root", "1", beforeCode);
    retag(media(b, u"two.flac"_s), "Second root", "1", beforeCode);
    {
        ScanRuntime scanner(profile, generation);
        scanner.scan(a.path());
        scanner.scan(b.path());
        scanner.stop();
    }
    const auto key = recordingKey(beforeCode);
    const auto anchor = m::TypeId::forAuthorityRecord(key).format();
    const auto imported = id("origin");
    const auto first = capture(path.corePath(), a.path(), "one.flac").capture.recording;
    const auto members = [&] {
        const auto core = take(d::CoreStore::open(path.corePath()));
        return take(core.canonical(d::AliasRelation::SameAs, first)).members.size();
    };
    owner = open(path, d::DomainOpen::ExistingPair);
    write(*owner, "root-coverage-authority", authority(key, anchor, imported, 150));
    take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{
        "root-coverage-grant", d::SetOriginTrust{imported, d::UserTrust::Grant}, {}}));
    owner.reset();
    {
        ScanRuntime scanner(profile, generation);
        require(QTest::qWaitFor([&] { return members() == 3; }, 5000),
            "Reopen without a producer did not reconcile two separately scanned roots");
        scanner.stop();
    }
    require(root.rename(u"b"_s, u"offline"_s), "Could not detach the same-key source root");
    owner = open(path, d::DomainOpen::ExistingPair);
    take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{
        "root-coverage-revoke", d::SetOriginTrust{imported, d::UserTrust::Revoke}, {}}));
    owner.reset();
    {
        ScanRuntime scanner(profile, generation);
        scanner.scan(a.path());
        require(members() == 3, "An offline member certified a partial recording bucket");
        require(scanner.scan(b.path()).enumerationIncomplete, "A missing member root looked complete");
        require(root.rename(u"offline"_s, u"b"_s), "Could not return the same-key root");
        require(scanner.scan(b.path()).indexed == 0 && members() == 1,
            "A verified unchanged root return did not settle the deferred revocation");
        scanner.stop();
    }
    std::cout << "Separate root restart, same-key outage and verified return qualified\n";
    return 0;
}

int qualifyScan()
{
    QTemporaryDir scratch;
    require(scratch.isValid() && qputenv("MUZAITEN_STATE_ROOT", scratch.filePath(u"profile"_s).toUtf8()),
        "Missing isolated scan profile");
    const auto profile = StoreGeneration::select();
    const auto generation = d::GenerationId::mint();
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    const auto &corePath = path.corePath();
    auto owner = open(path, d::DomainOpen::InitializePair);
    require(QDir(scratch.path()).mkdir(u"album"_s) && QDir(scratch.path()).mkdir(u"exact"_s), "Missing private audio directories");
    const QDir album(scratch.filePath(u"album"_s)), exactDir(scratch.filePath(u"exact"_s));
    const auto a = media(album, u"a.flac"_s), b = media(album, u"b�.flac"_s);
    const auto seed = media(exactDir, u"exact.flac"_s);
    retag(a, "Before", "1", beforeCode);
    retag(b, "Second", "2", beforeCode);
    retag(seed, "Exact slot", "1", beforeCode);
    stamp(a, 101000000);
    const auto initialStat = QFileInfo(a).size();

    const auto invalidMedia = media(album, u"invalid-original.flac"_s);
    retag(invalidMedia, "Different raw file", "3", afterCode);
    const auto nativeInvalid = album.absolutePath().toUtf8() + QByteArray("/b\xff.flac");
    require(std::rename(invalidMedia.toUtf8().constData(), nativeInvalid.constData()) == 0, "Could not create native invalid name");

    const auto root = take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{
        "seed-exact-root", d::BeginFileScan{exactDir.path().toStdString()}, {}}));
    struct stat st {};
    require(lstat(seed.toUtf8().constData(), &st) == 0, "Missing exact-slot audio");
    const auto exactPlaced = take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{"seed-exact-file",
        d::UpdateFilePlacements{*root.fileScan, {{"exact.flac", {},
            ScanFileSignature{st.st_size, st.st_mtim.tv_sec, static_cast<int>(st.st_mtim.tv_nsec)}}}}, {}}));
    const auto origin = take(take(d::CoreStore::open(corePath)).installation()).writerOrigin;
    const auto exactFile = exactPlaced.filePlacements.front().file;
    const auto existingEdition = id("release"), existingTrack = id("track"), otherTrack = id("track");
    const auto existingRecording = id("recording");
    auto firstTrack = object({{"id", text(existingTrack)}, {"position", number(1)}});
    auto secondTrack = object({{"id", text(otherTrack)}, {"position", number(2)}});
    m::Value::Array tracks;
    tracks.push_back(std::move(firstTrack));
    tracks.push_back(std::move(secondTrack));
    m::Value::Array mediaRows;
    mediaRows.push_back(object({{"position", number(1)}, {"tracks", {std::move(tracks)}}}));
    using enum m::RecordKind;
    auto complete = record(Release, existingEdition, {{"media", {std::move(mediaRows)}}});
    const auto editionBody = complete.body;
    write(*owner, "seed-specific-binding", {std::move(complete), record(Recording, existingRecording),
        record(File, exactFile, {{"locator", text(seed.toStdString())}}),
        link(id("link"), origin, exactFile, "file-of", existingTrack),
        link(id("link"), origin, existingTrack, "plays-recording", existingRecording)});
    {
        const auto prior = owner->sourceIndex();
        const auto last = take(take(d::CoreStore::open(corePath)).installation()).frontier;
        auto captureAttempt = lostCaptureCommand(corePath, seed);
        captureAttempt.id = "deny-first-file-observation";
        denyCoreCommit = true;
        const auto refused = submit<d::CoreCommandOutcome>(*owner, std::move(captureAttempt));
        require(!refused && refused.error().code == d::CoreErrorCode::Storage && !denyCoreCommit,
            "Fault reached a first completed capture before COMMIT");
        const auto afterFault = take(d::CoreStore::open(corePath));
        require(owner->sourceIndex() == prior && take(afterFault.installation()).frontier == last
            && !take(afterFault.currentFileCapture(exactFile)) && take(afterFault.pendingFileRead(seed.toStdString())),
            "Refused first capture leaked subjects, a current pointer or publication");
    }
    owner.reset();

    legacyScanWrites = 0;
    ScanRuntime run(profile, generation);
    require(QTest::qWaitFor([&] {
        const auto reader = d::CoreStore::open(corePath);
        if (!reader) return false;
        const auto current = reader->currentFileCapture(exactFile);
        return current && *current && (*current)->track.has_value();
    }, 5000), "Startup deferred metadata fill did not capture seeded pending placement");
    run.waitIdle();
    const auto mapped = capture(corePath, exactDir.path(), "exact.flac");
    require(mapped.edition == existingEdition && mapped.capture.recording == existingRecording
        && mapped.capture.track == existingTrack, "Exact pre-established edition slot was not reused");
    require(take(take(d::CoreStore::open(corePath)).find(existingEdition))->body == editionBody,
        "Local capture restated or modified an established layout");

    const auto cold = Clock::now();
    require(run.scan(album.path()).enumerated == 3, "Real directory enumeration did not preserve native paths");
    const auto coldMs = ms(Clock::now() - cold);
    const auto one = capture(corePath, album.path(), "a.flac");
    const auto two = capture(corePath, album.path(), "b\xef\xbf\xbd.flac");
    require(one.capture.recording != two.capture.recording && one.edition != two.edition
        && one.capture.track != two.capture.track
        && tagValues(two.metadata.tags, "TITLE") == std::vector<std::string>{"Second"},
        "Album identity or native name conflated independently captured files");
    const auto performer = capturedCredit(corePath, one, one.capture.recording);
    const auto albumArtist = capturedCredit(corePath, one, one.edition);
    require(performer != albumArtist && performer != capturedCredit(corePath, two, two.capture.recording)
        && capturedSubject(one, "work") != capturedSubject(two, "work")
        && capturedSubject(one, "release_group") != capturedSubject(two, "release_group"),
        "Observed names or codes crossed independent file subject boundaries");
    {
        const auto reader = take(d::CoreStore::open(corePath));
        const auto token = take(reader.fileRoot(album.path().toStdString()));
        const auto invalid = take(reader.filePlacement(token->root, "b\xff.flac"));
        require(invalid && invalid->retry && !invalid->pending && invalid->handle.file != two.placement.handle.file
            && !take(reader.currentFileCapture(invalid->handle.file)), "Invalid UTF-8 name captured its Unicode neighbor");
    }
    require(::unlink(nativeInvalid.constData()) == 0, "Could not remove synthetic invalid name");
    run.scan(album.path());

    const auto window = localWindow(one, two);
    const auto selected = lookup(run.caller, window, {}, {}, 2000);
    std::cout << "isolated cold album scan ms=" << coldMs << " runtime source p50/p99 ms="
              << selected.p50 << '/' << selected.p99 << " SQL reads on lookup=" << runtimeSql << '\n';
    for (std::size_t i = 0; i < window.size(); ++i)
        expect(selected.decisions, i, rt::SourceReason::Original, i == 2 ? two.placement.handle.file : one.placement.handle.file);
    auto wrongEdition = window;
    wrongEdition[0]->pinnedRelease = two.edition;
    expect(lookup(run.caller, wrongEdition, {}, {}).decisions, 0, rt::SourceReason::Unavailable, "");

    placementWrites = capturesWritten = 0;
    const auto warm = Clock::now();
    const auto stable = run.scan(album.path());
    require(stable.skipped == 2 && stable.indexed == 0 && placementWrites == 0 && capturesWritten == 0,
        "Unchanged warm scan rewrote placements or reread tags");
    std::cout << "isolated unchanged scan ms=" << ms(Clock::now() - warm) << " placement/capture writes=0/0\n";

    const QDir reverse(scratch.filePath(u"reverse"_s));
    const auto priority = reverse.filePath(u"priority %_"_s);
    require(QDir().mkpath(priority), "Could not create priority fixture directory");
    const auto reverseA = reverse.filePath(u"a.flac"_s);
    const auto reverseB = QDir(priority).filePath(u"b.flac"_s);
    require(QFile::copy(a, reverseA) && QFile::copy(b, reverseB), "Could not create reverse fixture album");
    require(run.scan(reverse.path(), false, false, false, priority).enumerated == 2
        && run.committedPaths == QStringList{reverseB, reverseA}, "Priority directory did not fill before its sibling");
    const auto reverseOne = capture(corePath, reverse.path(), "a.flac");
    const auto reverseTwo = capture(corePath, reverse.path(), "priority %_/b.flac");
    require(reverseOne.edition != reverseTwo.edition && reverseTwo.capture.recording != two.capture.recording
        && reverseOne.edition != mapped.edition, "Reverse order or a matching position equated unrelated slots");

    {
        const auto nativePriority = priority.toUtf8();
        require(chmod(nativePriority.constData(), 0) == 0, "Could not make private subtree unavailable");
        const auto restore = qScopeGuard([&] { (void)chmod(nativePriority.constData(), 0700); });
        require(run.scan(reverse.path()).enumerationIncomplete, "Partial walk counted as complete");
        const auto partial = lookup(run.caller, localWindow(reverseOne, reverseTwo), {}, {}).decisions;
        expect(partial, 0, rt::SourceReason::Original, reverseOne.placement.handle.file);
        expect(partial, 2, rt::SourceReason::Original, reverseTwo.placement.handle.file);
    }

    retag(a, "Edited", "1", beforeCode, false);
    stamp(a, 907000000);
    require(QFileInfo(a).size() == initialStat, "Synthetic subsecond retag changed file length");
    require(run.scan(album.path()).indexed == 1, "Same-second edit did not reach foreground capture");
    const auto edited = capture(corePath, album.path(), "a.flac");
    require(edited.placement.handle.file == one.placement.handle.file && edited.capture.recording == one.capture.recording
        && edited.edition == one.edition && edited.capture.evidence != one.capture.evidence,
        "Compatible retag changed stable identities or reused observation evidence");
    require(capturedCredit(corePath, edited, edited.capture.recording) == performer
        && capturedCredit(corePath, edited, edited.edition) == albumArtist
        && capturedSubject(edited, "work") == capturedSubject(one, "work")
        && capturedSubject(edited, "release_group") == capturedSubject(one, "release_group"),
        "Compatible retag reassigned file-local credit, work or release group");
    require(tagValues(edited.metadata.tags, "TITLE") == std::vector<std::string>{"Edited"}
        && !edited.metadata.tags.contains("GENRE")
        && tagValues(edited.metadata.tags, "MUSICBRAINZ_TRACKID") == std::vector<std::string>{beforeCode.toStdString()},
        "Current local capture lost a confirmed removal or unchanged identifier");
    require(take(take(d::CoreStore::open(corePath)).find(one.capture.evidence)).has_value(),
        "Retag dropped historical evidence");

    retag(a, "Forced", "1", beforeCode, false);
    stamp(a, 907000000);
    require(run.scan(album.path()).indexed == 1, "Ordinary scan missed the equal-size and mtime retag");
    const auto observed = capture(corePath, album.path(), "a.flac");
    require(tagValues(observed.metadata.tags, "TITLE") == std::vector<std::string>{"Forced"}
        && observed.capture.evidence != edited.capture.evidence && observed.capture.recording == one.capture.recording,
        "Ordinary scan failed to refresh the changed file while preserving recording identity");
    require(run.scan(album.path()).indexed == 0, "Unchanged native file observations reread media");
    require(run.scan(album.path(), true, false, true).indexed == 2,
        "Enabled-root force request did not reread both files");
    const auto forced = capture(corePath, album.path(), "a.flac");
    require(tagValues(forced.metadata.tags, "TITLE") == std::vector<std::string>{"Forced"}
        && forced.capture.recording == one.capture.recording && forced.capture.evidence == observed.capture.evidence,
        "Forced reread of unchanged facts changed their evidence or recording");

    const auto bad = scratch.filePath(u"retag-saved.flac"_s);
    require(QFile::rename(a, bad), "Could not preserve good fixture before rejected read");
    {
        QFile invalid(a);
        require(invalid.open(QIODevice::WriteOnly) && invalid.write("unreadable as audio") > 0,
            "Could not create rejected tag input");
    }
    const auto failedRead = run.scan(album.path());
    require(failedRead.indexed == 0 && failedRead.deferred == 1,
        "Unsuccessful audio read published or lost its retry status");
    const auto retained = capture(corePath, album.path(), "a.flac");
    require(retained.capture.evidence == forced.capture.evidence && retained.placement.retry
        && tagValues(retained.metadata.tags, "TITLE") == std::vector<std::string>{"Forced"},
        "Unsuccessful reread changed the current capture");
    rt::SourceAvailability previouslyPlayable;
    previouslyPlayable.localFiles.insert(retained.placement.handle.file);
    expect(lookup(run.caller, window, previouslyPlayable, {}).decisions, 0, rt::SourceReason::Unavailable, "");
    expect(lookup(run.caller, window, {}, {}).decisions, 2, rt::SourceReason::Original, two.placement.handle.file);
    require(QFile::remove(a) && QFile::rename(bad, a), "Could not restore good fixture after rejected read");
    require(run.scan(album.path()).indexed == 1, "Restored file did not complete its retry");
    require(capture(corePath, album.path(), "a.flac").capture.evidence == forced.capture.evidence,
        "Restoring equal capture facts minted duplicate evidence");
    expect(lookup(run.caller, window, {}, {}).decisions, 0, rt::SourceReason::Original, one.placement.handle.file);

    const auto awayChild = scratch.filePath(u"away-subdirectory"_s);
    const auto preservedChild = scanPathWitness(QFile::encodeName(reverseB).toStdString());
    require(preservedChild && QDir().rename(priority, awayChild), "Could not move the child directory");
    run.scan(reverse.path());
    require(QDir().rename(awayChild, priority)
        && scanPathWitness(QFile::encodeName(reverseB).toStdString()) == preservedChild,
        "Subdirectory round trip changed the contained file");
    require(run.scan(reverse.path()).indexed == 0, "A returning unchanged native file reopened media");
    const auto childReturned = capture(corePath, reverse.path(), "priority %_/b.flac");
    require(childReturned.placement.present && childReturned.capture.evidence == reverseTwo.capture.evidence,
        "A returning unchanged file lost its placement or capture");

    const auto nativeA = QFile::encodeName(a).toStdString();
    const auto nativeB = QFile::encodeName(b).toStdString();
    const auto beforeMove = scanPathWitness(nativeA);
    const auto away = scratch.filePath(u"away.flac"_s);
    require(QFile::rename(a, away), "Could not hide one file");
    run.scan(album.path());
    rt::SourceAvailability syntheticFallback;
    syntheticFallback.localFiles.insert(one.placement.handle.file);
    expect(lookup(run.caller, window, syntheticFallback, {}).decisions, 0, rt::SourceReason::Unavailable, "");
    require(std::get<d::LocalSourceAddress>(selected.decisions[0]->actual->address).managedPresent == true,
        "Later disappearance mutated an earlier source snapshot");
    expect(lookup(run.caller, window, {}, {}).decisions, 2, rt::SourceReason::Original, two.placement.handle.file);
    require(QFile::rename(away, a), "Could not return unchanged file");
    const auto returnedA = scanPathWitness(nativeA);
    require(run.scan(album.path()).indexed == (beforeMove != returnedA ? 1 : 0)
        && capture(corePath, album.path(), "a.flac").capture.evidence == forced.capture.evidence,
        "File return did not requalify exactly the changed native observation");
    expect(lookup(run.caller, window, {}, {}).decisions, 0, rt::SourceReason::Original, one.placement.handle.file);

    const auto beforeEmptyB = scanPathWitness(nativeB);
    const auto awayOther = scratch.filePath(u"away-other.flac"_s);
    require(QFile::rename(a, away) && QFile::rename(b, awayOther), "Could not empty fixture root");
    sourceWrites = placementWrites = capturesWritten = 0;
    require(run.scan(album.path()).enumerationIncomplete, "Populated empty root counted as complete");
    expect(lookup(run.caller, window, {}, {}).decisions, 0, rt::SourceReason::Unavailable, "");
    require(sourceWrites == 0 && placementWrites == 0 && capturesWritten == 0,
        "An empty root rewrote held sources, placements or captures");
    require(QFile::rename(away, a) && QFile::rename(awayOther, b), "Could not restore fixture root contents");
    const auto changedReturns = int(returnedA != scanPathWitness(nativeA)) + int(beforeEmptyB != scanPathWitness(nativeB));
    const auto returned = run.scan(album.path());
    require(returned.indexed == changedReturns && returned.skipped == 2 - changedReturns,
        "Return from empty root did not preserve unchanged files and requalify changed witnesses");

    require(QDir(scratch.path()).rename(u"album"_s, u"offline"_s), "Could not hide entire root");
    require(run.scan(album.path()).enumerationIncomplete, "Unavailable root counted as complete");
    expect(lookup(run.caller, window, {}, {}).decisions, 0, rt::SourceReason::Unavailable, "");
    expect(lookup(run.caller, localWindow(reverseOne, reverseTwo), {}, {}).decisions,
        0, rt::SourceReason::Original, reverseOne.placement.handle.file);
    require(capture(corePath, album.path(), "a.flac").placement.present, "Root loss rewrote durable placement");
    require(QDir(scratch.path()).rename(u"offline"_s, u"album"_s), "Could not return album root");
    require(run.scan(album.path(), false, true).canceled, "Ordinary runtime cancellation did not stop a scan");
    expect(lookup(run.caller, window, {}, {}).decisions, 0, rt::SourceReason::Unavailable, "");
    struct LegacyProbe { qsizetype tracks, configured, rootStamps; };
    const auto legacy = await<Async::Result<LegacyProbe>>([&](auto reply) {
        run.caller.queryValue(run.caller.aliveToken(), [root = album.path()](AppCore &core) {
            const auto fingerprints = core.database()->trackFingerprints();
            LegacyProbe probe{fingerprints ? static_cast<qsizetype>(fingerprints->size()) : -1, 0, 0};
            for (const auto &listed : core.database()->scanRoots()) {
                if (listed.path != root.toStdString()) continue;
                ++probe.configured;
                if (!listed.lastScannedAt.empty() || !listed.lastError.empty()) ++probe.rootStamps;
            }
            return probe;
        }, std::move(reply));
    });
    require(legacy.ok(), "Could not read the private legacy store tripwire");
    const auto &shadow = *legacy.value;
    std::cout << "Legacy tripwire rows/configured/stamps/writes=" << shadow.tracks << '/' << shadow.configured
              << '/' << shadow.rootStamps << '/' << legacyScanWrites << '\n';
    require(shadow.tracks == 0 && shadow.configured == 1 && shadow.rootStamps == 0 && legacyScanWrites == 0,
        "Isolated scans wrote through the legacy scan store");
    run.stop();

    owner = open(path, d::DomainOpen::ExistingPair);
    const auto unavailable = owner->sourceIndex();
    const auto rootId = std::get<d::LocalSourceAddress>(selected.decisions[0]->actual->address).scanRoot;
    require(rootId > 0 && !unavailable->rootAvailable(rootId), "Root loss was not durable");
    auto alternate = link(id("link"), origin, exactFile, "file-of", *one.capture.track);
    write(*owner, "independent-root-fallback", {std::move(alternate)});
    owner.reset();
    {
        ScanRuntime reopened(profile, generation);
        expect(lookup(reopened.caller, window, {}, {}).decisions, 0, rt::SourceReason::LocalAlternative, exactFile);
        sourceWrites = placementWrites = capturesWritten = 0;
        require(reopened.scan(album.path()).skipped == 2 && sourceWrites == 0
            && placementWrites == 0 && capturesWritten == 0, "Healthy root returned through the unchanged fast path");
        expect(lookup(reopened.caller, window, {}, {}).decisions, 0, rt::SourceReason::Original, one.placement.handle.file);
        require(rt::decideSources(unavailable, window, {}, {})[0]->reason == rt::SourceReason::Unavailable,
            "Recovery mutated an earlier immutable outage snapshot");
        require(capture(corePath, album.path(), "b\xef\xbf\xbd.flac").capture.recording == two.capture.recording,
            "Second local recording identity changed at restart");
        reopened.stop();
    }
    qualifiesSharing(corePath, forced, QDir(scratch.path()));
    creditAndSlotCorrections(profile, path, generation, QDir(scratch.path()));
    owner = open(path, d::DomainOpen::ExistingPair);
    captureRetry(*owner, corePath, album.path(), a, capture(corePath, album.path(), "a.flac"));
    replayAfterProcessLoss(owner, path, generation, a);
    std::cout << "Threaded isolated scan qualification passed\n";
    return 0;
}

int scannerMigration(char **argv)
{
    require(qputenv("MUZAITEN_STATE_ROOT", argv[2]), "Expected a private migration profile");
    const auto profile = StoreGeneration::select();
    const auto generation = take(d::GenerationId::parse(argv[3]));
    const auto core = take(d::CorePath::checked(profile.profile(), generation));
    const auto root = QString::fromUtf8(argv[4]);
    const auto original = capture(core, root, "a.flac");
    const auto oldEvidence = take(take(d::CoreStore::open(core)).find(original.capture.evidence));
    require(oldEvidence.has_value() && original.placement.present, "Missing held schema-9 capture");

    const auto creditRoot = QDir(QFileInfo(root).absolutePath()).filePath(u"credits"_s);
    const auto legacy = capture(core, creditRoot, "changes.flac");
    const auto legacyCredits = capturedCredits(core, legacy, legacy.capture.recording);
    rt::SourceWindow oldSlot;
    for (const auto &entry : take(take(d::CoreStore::open(core)).recordingSources(legacy.capture.recording))) {
        if (entry.id != legacy.placement.handle.file) continue;
        for (const auto &binding : entry.bindings) {
            if (binding.release && binding.target != *legacy.capture.track) {
                oldSlot[0] = rt::SourceOccurrence{"legacy-slot", legacy.capture.recording,
                    rt::OccurrenceSource{entry.id, {}, binding.target}, binding.release};
            }
        }
    }
    require(oldSlot[0].has_value(), "Missing independently unattributed legacy slot");

    ScanRuntime run(profile, generation);
    const auto window = localWindow(original, original);
    expect(lookup(run.caller, window, {}, {}).decisions, 0, rt::SourceReason::Unavailable, "");
    expect(lookup(run.caller, oldSlot, {}, {}).decisions, 0, rt::SourceReason::Original, legacy.placement.handle.file);
    const auto retained = capture(core, root, "a.flac");
    require(retained.placement.handle == original.placement.handle
        && retained.capture.evidence == original.capture.evidence && retained.capture.archive == original.capture.archive
        && take(take(d::CoreStore::open(core)).find(original.capture.evidence))->body == oldEvidence->body
        && capturedCredits(core, legacy, legacy.capture.recording) == legacyCredits,
        "Upgrade changed an original placement, private capture or archived evidence");
    if (std::string_view(argv[5]) == "recover") {
        sourceWrites = placementWrites = capturesWritten = 0;
        require(run.scan(root).skipped == 2 && sourceWrites == 0 && placementWrites == 0 && capturesWritten == 0,
            "An unchanged migrated root did not recover through the fast path");
        expect(lookup(run.caller, window, {}, {}).decisions, 0, rt::SourceReason::Original, retained.placement.handle.file);
        const auto media = QDir(creditRoot).filePath(u"changes.flac"_s);
        require(legacyCredits.size() == 2, "Missing original typed credits in the legacy fixture");
        retagCredits(media, "5", {legacyCredits[1].first.c_str(), legacyCredits[0].first.c_str()},
            "Beech & Cedar", 846000000);
        require(run.scan(creditRoot).indexed == 1, "Migrated file did not admit a new capture");
        const auto edited = capture(core, creditRoot, "changes.flac");
        require(capturedCredits(core, edited, edited.capture.recording) == Credits{legacyCredits[1], legacyCredits[0]},
            "Post-migration credit reorder failed to reuse the original typed witnesses");
        expect(lookup(run.caller, oldSlot, {}, {}).decisions, 0, rt::SourceReason::Original, legacy.placement.handle.file);
    }
    run.stop();
    std::cout << "Legacy scanner snapshot, outage, accepted support and current captures verified\n";
    return 0;
}

void measureRootTransition(d::DomainCoordinator &owner, std::string_view recording, std::string_view tier)
{
    const auto begun = take(submit<d::CoreCommandOutcome>(owner, d::CoreCommand{
        "root-open-" + std::string(tier), d::BeginFileScan{"/synthetic/" + std::string(tier)}, {}}));
    const auto root = begun.fileScan->root;
    const auto old = owner.sourceIndex();
    const auto entry = old->find(recording);
    projections = sourceWrites = 0;
    const auto started = Clock::now();
    d::CoreCommand outage{"root-offline-" + std::string(tier),
        d::FinishFileScan{*begun.fileScan, false, ScanRootAvailability::Unavailable}, {}};
    take(submit<d::CoreCommandOutcome>(owner, outage));
    const auto elapsed = ms(Clock::now() - started);
    const auto current = owner.sourceIndex();
    require(current->find(recording) == entry && old->rootAvailable(root) && !current->rootAvailable(root)
        && projections == 0 && sourceWrites == 0, "Root transition rebuilt source groups or changed an earlier reader");
    require(take(submit<d::CoreCommandOutcome>(owner, outage)).replayed && owner.sourceIndex() == current,
        "Replay republished the root transition");
    std::get<d::FinishFileScan>(outage.body).availability = ScanRootAvailability::Unobserved;
    const auto reused = submit<d::CoreCommandOutcome>(owner, outage);
    require(!reused && reused.error().code == d::CoreErrorCode::Rejected && owner.sourceIndex() == current,
        "Reused root completion ID changed its receipt body");
    std::cout << "root outage " << tier << " ms=" << elapsed << " source group reads/writes="
        << projections << '/' << sourceWrites << '\n';
}

int qualify(unsigned unrelated, unsigned alternatives)
{
    QTemporaryDir root;
    require(root.isValid() && qputenv("MUZAITEN_STATE_ROOT", root.path().toUtf8()), "Missing private test root");
    const auto profile = StoreGeneration::select();
    const auto &dirs = profile.profile();
    require(dirs.root == root.path() && dirs.data == root.filePath(u"data"_s)
        && dirs.state == root.filePath(u"state"_s) && dirs.cache == root.filePath(u"cache"_s)
        && dirs.config == root.filePath(u"config"_s), "Runtime qualification must use isolated state");
    const auto generation = d::GenerationId::mint();
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    auto owner = open(path, d::DomainOpen::InitializePair);
    require(!owner->sourceIndex()->find(id("recording")), "Fresh source index was not empty");
    const Example e;
    const auto origin = id("origin");
    take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{"grant", d::SetOriginTrust{
        origin, d::UserTrust::Grant}, {}}));
    write(*owner, "sources", e.records(origin));

    auto current = owner->sourceIndex();
    for (const auto &source : {e.local, e.otherLocal, e.original, e.privateListing, e.otherService})
        require(contains(*current, e.recording, source), "Missing accepted source");
    for (const auto &source : {e.unproved, e.candidate, e.denied, e.conflict})
        require(!contains(*current, e.recording, source), "Proposed, negative, or conflicted binding became a source");
    compare(*owner, e.recording);
    compare(*owner, e.alias);

    using enum m::RecordKind;
    const auto evidenceId = id("evidence");
    const auto evidence = record(Evidence, evidenceId, {{"subject", text(e.noMatch)}, {"kind", text("private-metadata/1")},
        {"value", object({{"source", object({{"listing", text(e.unproved)}})},
            {"fields", object({{"title", text("Same Title")}})}})},
        {"origin", text(origin)}, {"attribution", object({{"scope", text("private")}})},
        {"method", text("manual")}, {"at", number(1)}});
    projections = sourceWrites = 0;
    const auto observation = write(*owner, "metadata", {evidence});
    const auto replayed = write(*owner, "metadata", {evidence});
    const auto duplicate = write(*owner, "metadata-new-receipt", {evidence});
    require(observation.changed && replayed.replayed && !duplicate.changed, "Incorrect metadata/replay receipts");
    require(owner->sourceIndex() == current && !current->find(e.noMatch) && projections == 0 && sourceWrites == 0,
        "Metadata without a trusted recording binding did source index work");
    current.reset();

    commitBoundary(owner, path, e, origin);
    aliasesAndTrust(owner, path, e, origin);
    listingDisclosure(owner, path, origin, "account-one");
    listingDisclosure(owner, path, origin, "");
    measureChange(*owner, "small", e.recording, origin);
    measureRootTransition(*owner, e.recording, "small");
    const auto wide = id("recording");
    std::vector<std::string> wideListings(alternatives);
    std::ranges::generate(wideListings, [] { return id("listing"); });
    rt::SourceAvailability libraryAvailability;
    populate(*owner, origin, wide, unrelated, wideListings, libraryAvailability);
    measureChange(*owner, "large", e.recording, origin);
    measureRootTransition(*owner, e.recording, "large");
    compare(*owner, wide);

    owner.reset();
    owner = timedOpen(dirs, generation, false);
    require(contains(*owner->sourceIndex(), e.recording, e.original)
        && contains(*owner->sourceIndex(), wide, wideListings.back()),
        "Reopened writer did not publish the existing catalogue at readiness");
    compare(*owner, e.alias);
    owner.reset();

    runtimeChoices(profile, generation, e, wide, wideListings, std::move(libraryAvailability));
    std::cout << "Accepted source index qualification passed\n";
    return 0;
}

}

int nestedMountRegression(const char *scratchPath)
{
    const QString rootArea = QString::fromUtf8(scratchPath);
    require(qputenv("MUZAITEN_STATE_ROOT", (rootArea + u"/profile"_s).toUtf8()),
        "Could not set isolated state root for nested-mount regression");
    const auto profile = StoreGeneration::select();
    const auto generation = d::GenerationId::mint();
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    const auto &corePath = path.corePath();
    auto owner = open(path, d::DomainOpen::InitializePair);
    owner.reset();

    const QString stageRoot = rootArea + u"/stage"_s;
    const QString library = rootArea + u"/library"_s;
    const QString sameFsMount = library + u"/album-samefs"_s;
    const QString sameFsBacking = rootArea + u"/backing-samefs"_s;
    const QString albumMount = library + u"/album"_s;
    const QString backing = rootArea + u"/backing"_s;
    const QString plainAlbum = library + u"/plain-album"_s;
    const QString plainSub = plainAlbum + u"/sub"_s;
    require(QDir().mkpath(sameFsMount) && QDir().mkpath(sameFsBacking)
        && QDir().mkpath(albumMount) && QDir().mkpath(backing)
        && QDir().mkpath(plainSub)
        && mkdir(QFile::encodeName(stageRoot).constData(), 0700) == 0,
        "Could not create nested-mount regression directories");

    for (const QString &mountDir : {sameFsMount, albumMount}) {
        QFile readme(mountDir + u"/README.txt"_s);
        require(readme.open(QIODevice::WriteOnly) && readme.write("underlying unmounted album stub") > 0,
            "Could not create underlying album/README.txt");
    }

    struct stat underlyingSameFsStat {};
    require(lstat(QFile::encodeName(sameFsMount).constData(), &underlyingSameFsStat) == 0,
        "Could not stat underlying same-fs mountpoint directory");

    bool sameFsMounted = false;
    bool backingMounted = false;
    bool albumMounted = false;
    const auto cleanupMounts = qScopeGuard([&] {
        if (sameFsMounted) umount2(QFile::encodeName(sameFsMount).constData(), 0);
        if (albumMounted) umount2(QFile::encodeName(albumMount).constData(), 0);
        if (backingMounted) umount2(QFile::encodeName(backing).constData(), 0);
    });
    require(mount(QFile::encodeName(sameFsBacking).constData(), QFile::encodeName(sameFsMount).constData(),
        nullptr, MS_BIND, nullptr) == 0,
        "Could not bind-mount same-filesystem backing directory onto library/album-samefs");
    sameFsMounted = true;
    require(mount("tmpfs", QFile::encodeName(backing).constData(), "tmpfs", 0, nullptr) == 0,
        "Could not mount private tmpfs backing volume for nested-mount regression");
    backingMounted = true;
    require(mount(QFile::encodeName(backing).constData(), QFile::encodeName(albumMount).constData(),
        nullptr, MS_BIND, nullptr) == 0,
        "Could not bind-mount backing volume onto library/album");
    albumMounted = true;

    struct stat libStat {}, sameFsStat {}, sameFsBackingStat {}, albumStat {};
    require(lstat(QFile::encodeName(library).constData(), &libStat) == 0
        && lstat(QFile::encodeName(sameFsMount).constData(), &sameFsStat) == 0
        && lstat(QFile::encodeName(sameFsBacking).constData(), &sameFsBackingStat) == 0
        && lstat(QFile::encodeName(albumMount).constData(), &albumStat) == 0
        && libStat.st_dev == sameFsStat.st_dev
        && sameFsStat.st_ino == sameFsBackingStat.st_ino
        && sameFsStat.st_ino != underlyingSameFsStat.st_ino
        && libStat.st_dev != albumStat.st_dev,
        "Nested mounts did not establish both same-filesystem and distinct-filesystem bind boundaries");

    const auto makeNestedRated = [&](const QString &dirPath, const QString &fileName, const char *title, const char *pos) {
        const auto filePath = media(QDir(dirPath), fileName);
        retag(filePath, title, pos, {});
        TagLib::FileRef ref(QFile::encodeName(filePath).constData(), false);
        require(!ref.isNull(), "Could not tag nested-mount fixture");
        auto props = ref.file()->properties();
        props.replace("RATING", TagLib::StringList("85"));
        props.replace("FMPS_RATING", TagLib::StringList("0.85"));
        require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
            "Could not save initial rating on nested-mount fixture");
        return filePath;
    };

    // Include an audio sibling directly under library on the host device to verify it cannot
    // override unmounting of either nested album volume.
    makeNestedRated(library, u"host-sibling.flac"_s, "Host Sibling", "9");

    // Control 1: same-filesystem bind mount fixtures (modern, legacy pre-MNT1, and unavailable statx).
    const auto sameFsMatch = makeNestedRated(sameFsMount, u"match.flac"_s, "SameFs Mount Match", "1");
    const auto sameFsPub = makeNestedRated(sameFsMount, u"pub.flac"_s, "SameFs Mount Pub", "2");
    const auto legacySameFsMatch = makeNestedRated(sameFsMount, u"legacy-match.flac"_s, "Legacy SameFs Match", "7");
    const auto legacySameFsPub = makeNestedRated(sameFsMount, u"legacy-pub.flac"_s, "Legacy SameFs Pub", "8");
    const auto noStatxSameFsMatch = makeNestedRated(sameFsMount, u"nostatx-match.flac"_s, "NoStatx SameFs Match", "10");
    const auto noStatxSameFsPub = makeNestedRated(sameFsMount, u"nostatx-pub.flac"_s, "NoStatx SameFs Pub", "11");
    const auto sameFsDelFile = makeNestedRated(sameFsMount, u"del-file.flac"_s, "SameFs Mount Del File", "3");
    const QString sameFsSub = sameFsMount + u"/sub"_s;
    require(QDir().mkpath(sameFsSub), "Could not create same-fs nested mount sub-album directory");
    const auto sameFsDelDirTrack = makeNestedRated(sameFsSub, u"del-dir.flac"_s, "SameFs Mount Del Dir", "4");

    // Control 2: distinct-filesystem (tmpfs) bind mount fixtures.
    const auto nestedMatch = makeNestedRated(albumMount, u"match.flac"_s, "Nested Mount Match", "1");
    const auto nestedPub = makeNestedRated(albumMount, u"pub.flac"_s, "Nested Mount Pub", "2");
    const auto delFile = makeNestedRated(albumMount, u"del-file.flac"_s, "Nested Mount Del File", "3");
    const QString nestedSub = albumMount + u"/sub"_s;
    require(QDir().mkpath(nestedSub), "Could not create nested mount sub-album directory");
    const auto delDirTrack = makeNestedRated(nestedSub, u"del-dir.flac"_s, "Nested Mount Del Dir", "4");

    // Control 4: ordinary directories with no bind mount.
    const auto plainDelFile = makeNestedRated(plainAlbum, u"plain-del.flac"_s, "Plain Del File", "5");
    const auto plainDelDirTrack = makeNestedRated(plainSub, u"plain-sub.flac"_s, "Plain Del Dir", "6");

    {
        ScanRuntime runtime(profile, generation);
        runtime.scan(library);
        runtime.stop();
    }

    const auto queryIntent = [&](std::int64_t idValue) {
        return coreSql(profile, generation,
            "SELECT i.disposition, p.settled FROM ops_rating_intent i "
            "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
            {std::to_string(idValue)});
    };

    const auto stageNoOp = [&](d::DomainCoordinator &writer, const QString &filePath, std::string &attemptOut) {
        const auto outcome = take(submit<d::CoreCommandOutcome>(writer,
            ratingCommand(corePath, filePath, id("edit"), 85)));
        const auto intentId = outcome.ratingTargets.front().id;
        attemptOut = id("edit");
        take(submit<d::CoreCommandOutcome>(writer, d::CoreCommand{attemptOut,
            d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
        auto stage = muzaiten::scanner::prepareCoreRatingMirror(corePath, intentId, attemptOut, stageRoot.toStdString());
        require(stage.has_value(), "Could not prepare nested-mount 85 mirror");
        auto pub = muzaiten::scanner::RatingFilePublication::prepare(*stage);
        require(pub.has_value() && !pub->hasStage(), "Expected no-op manifest for nested-mount 85");
        take(await<d::CoreResult<void>>([&](auto reply) {
            take(writer.recordRatingJournal(writer.aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
        }));
        return intentId;
    };

    // Exercise Control 1: same-filesystem bind mount unmount/rebind on both 85 and 87.
    const auto sameFsMatchDigest = digest(sameFsMatch);
    std::int64_t sameFsMatchIntent = 0, sameFsPubIntent = 0;
    std::string sameFsMatchAttempt, sameFsPubAttempt, sameFsPubBackupRel;
    QByteArray sameFsPubDigest, sameFsPubBackupDigest;
    {
        auto writer = open(path, d::DomainOpen::ExistingPair);
        sameFsMatchIntent = stageNoOp(*writer, sameFsMatch, sameFsMatchAttempt);

        const auto pOut = take(submit<d::CoreCommandOutcome>(*writer,
            ratingCommand(corePath, sameFsPub, id("edit"), 87)));
        sameFsPubIntent = pOut.ratingTargets.front().id;
        sameFsPubAttempt = id("edit");
        take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{sameFsPubAttempt,
            d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, sameFsPubIntent, {}}, {}}));
        auto pStage = muzaiten::scanner::prepareCoreRatingMirror(corePath, sameFsPubIntent, sameFsPubAttempt, stageRoot.toStdString());
        require(pStage.has_value(), "Could not prepare same-fs nested-mount 87 mirror");
        auto pPub = muzaiten::scanner::RatingFilePublication::prepare(*pStage);
        require(pPub.has_value() && pPub->hasStage(), "Expected staged manifest for same-fs nested-mount 87");
        const auto pubBackup = pPub->originalBackupPath();
        const auto restoredManifest = d::RatingPublicationProof::restore(pPub->manifest());
        require(restoredManifest.has_value()
            && restoredManifest->nestedMountsObserved
            && restoredManifest->nestedMounts.size() == 1
            && restoredManifest->nestedMounts.front().relativePath == "album-samefs"
            && restoredManifest->nestedMounts.front().device == static_cast<std::uint64_t>(sameFsBackingStat.st_dev)
            && restoredManifest->nestedMounts.front().inode == static_cast<std::uint64_t>(sameFsBackingStat.st_ino),
            "Same-fs nested-mount manifest did not persist exact nested mount boundary identity");
        take(await<d::CoreResult<void>>([&](auto reply) {
            take(writer->recordRatingJournal(writer->aliveToken(), pStage->claim(), pPub->manifest(), std::move(reply)));
        }));
        require(pPub->publish() == muzaiten::scanner::RatingFilePublication::State::Published,
            "Could not publish same-fs nested-mount 87 fixture");
        sameFsPubBackupRel = QDir(sameFsMount).relativeFilePath(QFile::decodeName(pubBackup.c_str())).toStdString();
        sameFsPubDigest = digest(sameFsPub);
        sameFsPubBackupDigest = digest(QFile::decodeName(pubBackup.c_str()));

        // Unmount only library/album-samefs: root keeps (dev, ino) AND exposed album keeps same st_dev.
        require(umount2(QFile::encodeName(sameFsMount).constData(), 0) == 0,
            "Could not unmount same-fs nested album volume");
        sameFsMounted = false;
        struct stat libAfter {}, exposedAfter {};
        require(lstat(QFile::encodeName(library).constData(), &libAfter) == 0
            && libAfter.st_dev == libStat.st_dev && libAfter.st_ino == libStat.st_ino
            && lstat(QFile::encodeName(sameFsMount).constData(), &exposedAfter) == 0
            && exposedAfter.st_dev == libStat.st_dev
            && exposedAfter.st_ino == underlyingSameFsStat.st_ino,
            "Unmounting same-fs bind mount did not expose underlying same-device directory");

        const auto directM = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
            take(writer->settleRatingPublication(writer->aliveToken(), sameFsMatchIntent, sameFsMatchAttempt,
                d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), false));
        });
        const auto directP = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
            take(writer->settleRatingPublication(writer->aliveToken(), sameFsPubIntent, sameFsPubAttempt,
                d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), true));
        });
        require(!directM && directM.error().code == d::CoreErrorCode::StaleRevision
            && !directP && directP.error().code == d::CoreErrorCode::StaleRevision,
            "Direct settlement bypassed unmounted same-fs nested album bind mount");
    }
    {
        ScanRuntime runtime(profile, generation);
        runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
        waitRatingIdle(runtime);
        const auto mRow = queryIntent(sameFsMatchIntent);
        const auto pRow = queryIntent(sameFsPubIntent);
        require(mRow.size() == 1 && mRow[0][0] == std::string("0") && mRow[0][1] == std::string("0")
            && pRow.size() == 1 && pRow[0][0] == std::string("0") && pRow[0][1] == std::string("0"),
            "Worker recovery finalized ExternalConflict after unmounting same-fs nested album bind mount");
        const auto backingBackup = QDir(sameFsBacking).filePath(QString::fromStdString(sameFsPubBackupRel));
        require(QFileInfo::exists(backingBackup) && digest(backingBackup) == sameFsPubBackupDigest,
            "Deferred same-fs nested-mount recovery disturbed backing side/original");
        runtime.stop();
    }

    // Rebind the exact same-fs backing directory and rescan: both journals must settle cleanly.
    require(mount(QFile::encodeName(sameFsBacking).constData(), QFile::encodeName(sameFsMount).constData(),
        nullptr, MS_BIND, nullptr) == 0,
        "Could not rebind same-fs nested album volume");
    sameFsMounted = true;
    {
        ScanRuntime runtime(profile, generation);
        runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
        runtime.scan(library);
        require(QTest::qWaitFor([&] {
            const auto mRow = queryIntent(sameFsMatchIntent);
            const auto pRow = queryIntent(sameFsPubIntent);
            return mRow.size() == 1 && mRow[0][0] == std::string("11") && mRow[0][1] == std::string("1")
                && pRow.size() == 1 && pRow[0][0] == std::string("12") && pRow[0][1] == std::string("1");
        }, 10000), "Rebound same-fs nested album volume did not settle Matching and Published");
        waitRatingIdle(runtime);
        require(QDir(sameFsMount).entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
            "Rebound same-fs nested album Published journal did not retire side/original");
        require(digest(sameFsMatch) == sameFsMatchDigest && digest(sameFsPub) == sameFsPubDigest,
            "Rebound same-fs nested album recovery altered file digests");
        {
            TagLib::FileRef refM(QFile::encodeName(sameFsMatch).constData(), false);
            TagLib::FileRef refP(QFile::encodeName(sameFsPub).constData(), false);
            require(!refM.isNull() && refM.file()->properties().value("RATING") == TagLib::StringList("85")
                && !refP.isNull() && refP.file()->properties().value("RATING") == TagLib::StringList("87"),
                "Rebound same-fs nested album files did not preserve RATING 85 and 87");
        }
        runtime.stop();
    }

    // Exercise Control 1b and 1c: legacy pre-MNT1 v1 manifests (no MNT1 extension bytes) AND
    // unavailable-statx observations (mountIdMask == 0) on an unmounted same-filesystem bind mount
    // must defer intact journals and settle cleanly on rebind.
    {
        auto zeroMountIdProbe = [](int fd) -> std::optional<d::RatingPublicationProof::DirectoryMountInfo> {
            struct stat st {};
            if (fstat(fd, &st) != 0 || (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode)))
                return {};
            return d::RatingPublicationProof::DirectoryMountInfo{
                static_cast<std::uint64_t>(st.st_dev), static_cast<std::uint64_t>(st.st_ino), 0, 0};
        };
        const auto zeroSameFs = d::RatingPublicationProof::observeNestedMounts(
            library.toStdString(), noStatxSameFsPub.toStdString(),
            static_cast<std::uint64_t>(sameFsStat.st_dev), static_cast<std::uint64_t>(sameFsStat.st_ino),
            zeroMountIdProbe);
        require(!zeroSameFs.has_value(),
            "observeNestedMounts claimed mount-free when statx mount IDs were unavailable on bind mount");
        require(d::RatingPublicationProof::verifyAnchoredParent(
            library.toStdString(), noStatxSameFsPub.toStdString(),
            static_cast<std::uint64_t>(sameFsStat.st_dev), static_cast<std::uint64_t>(sameFsStat.st_ino)),
            "verifyAnchoredParent rejected anchored bind-mount parent when statx mount IDs were unavailable");
        const auto zeroPlain = d::RatingPublicationProof::observeNestedMounts(
            library.toStdString(), plainDelFile.toStdString(), 0, 0, zeroMountIdProbe);
        require(!zeroPlain.has_value(),
            "observeNestedMounts claimed mount-free when statx mount IDs were unavailable on plain path");

        // Partial unavailable statx (root has a mount ID, child directory returns mountIdMask == 0).
        auto childZeroProbe = [](int dirFd) -> std::optional<d::RatingPublicationProof::DirectoryMountInfo> {
            struct stat st {};
            if (fstat(dirFd, &st) != 0 || !S_ISDIR(st.st_mode))
                return {};
            const bool isFirst = static_cast<std::uint64_t>(st.st_ino) != 0;
            struct statx stx {};
            const int rc = statx(dirFd, "", AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW, STATX_BASIC_STATS | STATX_MNT_ID, &stx);
            if (rc != 0) return {};
            // Strip mount ID on nested directories (identified by lacking host-sibling.flac).
            struct stat sibling {};
            const bool isRoot = fstatat(dirFd, "host-sibling.flac", &sibling, AT_SYMLINK_NOFOLLOW) == 0;
            return d::RatingPublicationProof::DirectoryMountInfo{
                static_cast<std::uint64_t>(st.st_dev), static_cast<std::uint64_t>(st.st_ino),
                isRoot && isFirst ? static_cast<std::uint64_t>(stx.stx_mnt_id) : 0,
                isRoot && isFirst ? static_cast<std::uint32_t>(STATX_MNT_ID) : 0};
        };
        const auto partialZero = d::RatingPublicationProof::observeNestedMounts(
            library.toStdString(), noStatxSameFsPub.toStdString(),
            static_cast<std::uint64_t>(sameFsStat.st_dev), static_cast<std::uint64_t>(sameFsStat.st_ino),
            childZeroProbe);
        require(!partialZero.has_value(),
            "observeNestedMounts accepted a child directory whose statx mount ID mask was zero");

        const auto stripToUnobservedV1 = [](const std::string &fullManifest) -> std::string {
            auto restored = d::RatingPublicationProof::restore(fullManifest);
            require(restored.has_value() && restored->nestedMountsObserved,
                "Expected modern manifest with MNT1 extension before stripping to legacy v1");
            restored->nestedMountsObserved = false;
            restored->nestedMounts.clear();
            const std::string stripped = restored->manifest();
            require(stripped.size() < fullManifest.size()
                && fullManifest.starts_with(stripped)
                && fullManifest.compare(stripped.size(), 4, "MNT1") == 0,
                "Unobserved legacy v1 manifest did not match exact pre-MNT1 prefix bytes");
            const auto check = d::RatingPublicationProof::restore(stripped);
            require(check.has_value() && !check->nestedMountsObserved && check->nestedMounts.empty(),
                "Legacy v1 manifest without MNT1 did not restore with nestedMountsObserved == false");
            return stripped;
        };

        const auto legacyMatchDigest = digest(legacySameFsMatch);
        const auto noStatxMatchDigest = digest(noStatxSameFsMatch);
        std::int64_t legacyMatchIntent = 0, legacyPubIntent = 0;
        std::int64_t noStatxMatchIntent = 0, noStatxPubIntent = 0;
        std::string legacyMatchAttempt, legacyPubAttempt, legacyPubBackupRel;
        std::string noStatxMatchAttempt, noStatxPubAttempt, noStatxPubBackupRel;
        QByteArray legacyPubDigest, legacyPubBackupDigest;
        QByteArray noStatxPubDigest, noStatxPubBackupDigest;
        {
            auto writer = open(path, d::DomainOpen::ExistingPair);
            const auto stageUnobservedPair = [&](const QString &matchFile, const QString &pubFile,
                std::int64_t &matchIntentOut, std::string &matchAttemptOut,
                std::int64_t &pubIntentOut, std::string &pubAttemptOut,
                std::string &backupRelOut, QByteArray &pubDigestOut, QByteArray &backupDigestOut) {
                const auto mOut = take(submit<d::CoreCommandOutcome>(*writer,
                    ratingCommand(corePath, matchFile, id("edit"), 85)));
                matchIntentOut = mOut.ratingTargets.front().id;
                matchAttemptOut = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{matchAttemptOut,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, matchIntentOut, {}}, {}}));
                auto mStage = muzaiten::scanner::prepareCoreRatingMirror(corePath, matchIntentOut, matchAttemptOut, stageRoot.toStdString());
                require(mStage.has_value(), "Could not prepare unobserved same-fs 85 mirror");
                auto mPub = muzaiten::scanner::RatingFilePublication::prepare(*mStage);
                require(mPub.has_value() && !mPub->hasStage(), "Expected no-op manifest for unobserved same-fs 85");
                const std::string mLegacy = stripToUnobservedV1(mPub->manifest());
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), mStage->claim(), mLegacy, std::move(reply)));
                }));

                const auto pOut = take(submit<d::CoreCommandOutcome>(*writer,
                    ratingCommand(corePath, pubFile, id("edit"), 87)));
                pubIntentOut = pOut.ratingTargets.front().id;
                pubAttemptOut = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{pubAttemptOut,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, pubIntentOut, {}}, {}}));
                auto pStage = muzaiten::scanner::prepareCoreRatingMirror(corePath, pubIntentOut, pubAttemptOut, stageRoot.toStdString());
                require(pStage.has_value(), "Could not prepare unobserved same-fs 87 mirror");
                auto pPub = muzaiten::scanner::RatingFilePublication::prepare(*pStage);
                require(pPub.has_value() && pPub->hasStage(), "Expected staged manifest for unobserved same-fs 87");
                const auto backupPath = pPub->originalBackupPath();
                const std::string pLegacy = stripToUnobservedV1(pPub->manifest());
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), pStage->claim(), pLegacy, std::move(reply)));
                }));
                require(pPub->publish() == muzaiten::scanner::RatingFilePublication::State::Published,
                    "Could not publish unobserved same-fs 87 fixture");
                backupRelOut = QDir(sameFsMount).relativeFilePath(QFile::decodeName(backupPath.c_str())).toStdString();
                pubDigestOut = digest(pubFile);
                backupDigestOut = digest(QFile::decodeName(backupPath.c_str()));
            };

            stageUnobservedPair(legacySameFsMatch, legacySameFsPub,
                legacyMatchIntent, legacyMatchAttempt, legacyPubIntent, legacyPubAttempt,
                legacyPubBackupRel, legacyPubDigest, legacyPubBackupDigest);
            stageUnobservedPair(noStatxSameFsMatch, noStatxSameFsPub,
                noStatxMatchIntent, noStatxMatchAttempt, noStatxPubIntent, noStatxPubAttempt,
                noStatxPubBackupRel, noStatxPubDigest, noStatxPubBackupDigest);

            require(umount2(QFile::encodeName(sameFsMount).constData(), 0) == 0,
                "Could not unmount same-fs bind mount for legacy/no-statx regression");
            sameFsMounted = false;

            for (const auto &[intentId, attemptId, touched] : {
                    std::tuple{legacyMatchIntent, legacyMatchAttempt, false},
                    std::tuple{legacyPubIntent, legacyPubAttempt, true},
                    std::tuple{noStatxMatchIntent, noStatxMatchAttempt, false},
                    std::tuple{noStatxPubIntent, noStatxPubAttempt, true}}) {
                const auto direct = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                    take(writer->settleRatingPublication(writer->aliveToken(), intentId, attemptId,
                        d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), touched));
                });
                require(!direct && direct.error().code == d::CoreErrorCode::StaleRevision,
                    "Direct settlement finalized ExternalConflict on unmounted same-fs bind mount for legacy/no-statx manifest");
            }
        }
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            waitRatingIdle(runtime);
            for (const auto intentId : {legacyMatchIntent, legacyPubIntent, noStatxMatchIntent, noStatxPubIntent}) {
                const auto row = queryIntent(intentId);
                require(row.size() == 1 && row[0][0] == std::string("0") && row[0][1] == std::string("0"),
                    "Worker recovery finalized ExternalConflict on unmounted same-fs bind mount for legacy/no-statx manifest");
            }
            const auto legacyBackup = QDir(sameFsBacking).filePath(QString::fromStdString(legacyPubBackupRel));
            const auto noStatxBackup = QDir(sameFsBacking).filePath(QString::fromStdString(noStatxPubBackupRel));
            require(QFileInfo::exists(legacyBackup) && digest(legacyBackup) == legacyPubBackupDigest
                && QFileInfo::exists(noStatxBackup) && digest(noStatxBackup) == noStatxPubBackupDigest,
                "Deferred legacy/no-statx same-fs recovery disturbed backing side/original");
            runtime.stop();
        }
        require(mount(QFile::encodeName(sameFsBacking).constData(), QFile::encodeName(sameFsMount).constData(),
            nullptr, MS_BIND, nullptr) == 0,
            "Could not rebind same-fs bind mount for legacy/no-statx regression");
        sameFsMounted = true;
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            runtime.scan(library);
            require(QTest::qWaitFor([&] {
                const auto lm = queryIntent(legacyMatchIntent);
                const auto lp = queryIntent(legacyPubIntent);
                const auto nm = queryIntent(noStatxMatchIntent);
                const auto np = queryIntent(noStatxPubIntent);
                return lm.size() == 1 && lm[0][0] == std::string("11") && lm[0][1] == std::string("1")
                    && lp.size() == 1 && lp[0][0] == std::string("12") && lp[0][1] == std::string("1")
                    && nm.size() == 1 && nm[0][0] == std::string("11") && nm[0][1] == std::string("1")
                    && np.size() == 1 && np[0][0] == std::string("12") && np[0][1] == std::string("1");
            }, 10000), "Rebound same-fs bind mount did not settle legacy/no-statx Matching and Published journals");
            waitRatingIdle(runtime);
            require(QDir(sameFsMount).entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                "Rebound same-fs legacy/no-statx Published journals did not retire side/original");
            require(digest(legacySameFsMatch) == legacyMatchDigest && digest(legacySameFsPub) == legacyPubDigest
                && digest(noStatxSameFsMatch) == noStatxMatchDigest && digest(noStatxSameFsPub) == noStatxPubDigest,
                "Rebound same-fs legacy/no-statx recovery altered file digests");
            runtime.stop();
        }
    }

    // Exercise Control 2: distinct-filesystem (tmpfs) nested mount unmount/remount.
    const auto matchDigest = digest(nestedMatch);
    std::int64_t matchIntent = 0, pubIntent = 0;
    std::string matchAttempt, pubAttempt, pubBackupRel;
    QByteArray pubDigest, pubBackupDigest;
    {
        auto writer = open(path, d::DomainOpen::ExistingPair);
        matchIntent = stageNoOp(*writer, nestedMatch, matchAttempt);

        const auto pOut = take(submit<d::CoreCommandOutcome>(*writer,
            ratingCommand(corePath, nestedPub, id("edit"), 87)));
        pubIntent = pOut.ratingTargets.front().id;
        pubAttempt = id("edit");
        take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{pubAttempt,
            d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, pubIntent, {}}, {}}));
        auto pStage = muzaiten::scanner::prepareCoreRatingMirror(corePath, pubIntent, pubAttempt, stageRoot.toStdString());
        require(pStage.has_value(), "Could not prepare nested-mount 87 mirror");
        auto pPub = muzaiten::scanner::RatingFilePublication::prepare(*pStage);
        require(pPub.has_value() && pPub->hasStage(), "Expected staged manifest for nested-mount 87");
        const auto pubBackup = pPub->originalBackupPath();
        take(await<d::CoreResult<void>>([&](auto reply) {
            take(writer->recordRatingJournal(writer->aliveToken(), pStage->claim(), pPub->manifest(), std::move(reply)));
        }));
        require(pPub->publish() == muzaiten::scanner::RatingFilePublication::State::Published,
            "Could not publish nested-mount 87 fixture");
        pubBackupRel = QDir(albumMount).relativeFilePath(QFile::decodeName(pubBackup.c_str())).toStdString();
        pubDigest = digest(nestedPub);
        pubBackupDigest = digest(QFile::decodeName(pubBackup.c_str()));

        // Unmount only library/album so library keeps its exact (dev, ino) while album switches to libStat.st_dev.
        require(umount2(QFile::encodeName(albumMount).constData(), 0) == 0,
            "Could not unmount nested album volume");
        albumMounted = false;
        struct stat libAfter {}, albumAfter {};
        require(lstat(QFile::encodeName(library).constData(), &libAfter) == 0
            && libAfter.st_dev == libStat.st_dev && libAfter.st_ino == libStat.st_ino
            && lstat(QFile::encodeName(albumMount).constData(), &albumAfter) == 0
            && albumAfter.st_dev == libStat.st_dev,
            "Unmounting nested album did not leave scan root unchanged and album on root device");

        const auto directM = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
            take(writer->settleRatingPublication(writer->aliveToken(), matchIntent, matchAttempt,
                d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), false));
        });
        const auto directP = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
            take(writer->settleRatingPublication(writer->aliveToken(), pubIntent, pubAttempt,
                d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), true));
        });
        require(!directM && directM.error().code == d::CoreErrorCode::StaleRevision
            && !directP && directP.error().code == d::CoreErrorCode::StaleRevision,
            "Direct settlement bypassed unmounted nested album volume under unchanged scan root");
    }

    {
        ScanRuntime runtime(profile, generation);
        runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
        waitRatingIdle(runtime);
        const auto mRow = queryIntent(matchIntent);
        const auto pRow = queryIntent(pubIntent);
        require(mRow.size() == 1 && mRow[0][0] == std::string("0") && mRow[0][1] == std::string("0")
            && pRow.size() == 1 && pRow[0][0] == std::string("0") && pRow[0][1] == std::string("0"),
            "Worker recovery finalized ExternalConflict after unmounting nested album volume");
        const auto backingBackup = QDir(backing).filePath(QString::fromStdString(pubBackupRel));
        require(QFileInfo::exists(backingBackup) && digest(backingBackup) == pubBackupDigest,
            "Deferred nested-mount recovery disturbed backing side/original");
        runtime.stop();
    }

    // Remount the exact nested album volume and rescan: both journals must settle cleanly.
    require(mount(QFile::encodeName(backing).constData(), QFile::encodeName(albumMount).constData(),
        nullptr, MS_BIND, nullptr) == 0,
        "Could not remount nested album volume");
    albumMounted = true;
    {
        ScanRuntime runtime(profile, generation);
        runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
        runtime.scan(library);
        require(QTest::qWaitFor([&] {
            const auto mRow = queryIntent(matchIntent);
            const auto pRow = queryIntent(pubIntent);
            return mRow.size() == 1 && mRow[0][0] == std::string("11") && mRow[0][1] == std::string("1")
                && pRow.size() == 1 && pRow[0][0] == std::string("12") && pRow[0][1] == std::string("1");
        }, 10000), "Remounted nested album volume did not settle Matching and Published");
        waitRatingIdle(runtime);
        require(QDir(albumMount).entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
            "Remounted nested album Published journal did not retire side/original");
        require(digest(nestedMatch) == matchDigest && digest(nestedPub) == pubDigest,
            "Remounted nested album recovery altered file digests");
        {
            TagLib::FileRef refM(QFile::encodeName(nestedMatch).constData(), false);
            TagLib::FileRef refP(QFile::encodeName(nestedPub).constData(), false);
            require(!refM.isNull() && refM.file()->properties().value("RATING") == TagLib::StringList("85")
                && !refP.isNull() && refP.file()->properties().value("RATING") == TagLib::StringList("87"),
                "Remounted nested album files did not preserve RATING 85 and 87");
        }
        runtime.stop();
    }

    // Controls 3 and 4: ordinary file and subdirectory deletion inside still-mounted bind mounts
    // (both same-filesystem and distinct-filesystem) AND positively observed mount-free directories
    // (MNT1 count = 0) must finalize ExternalConflict (15, 1).
    std::int64_t sameFsDelFileIntent = 0, sameFsDelDirIntent = 0;
    std::int64_t delFileIntent = 0, delDirIntent = 0;
    std::int64_t plainDelFileIntent = 0, plainDelDirIntent = 0;
    {
        auto writer = open(path, d::DomainOpen::ExistingPair);
        std::string a1, a2, a3, a4, a5, a6;
        sameFsDelFileIntent = stageNoOp(*writer, sameFsDelFile, a1);
        sameFsDelDirIntent = stageNoOp(*writer, sameFsDelDirTrack, a2);
        delFileIntent = stageNoOp(*writer, delFile, a3);
        delDirIntent = stageNoOp(*writer, delDirTrack, a4);
        plainDelFileIntent = stageNoOp(*writer, plainDelFile, a5);
        plainDelDirIntent = stageNoOp(*writer, plainDelDirTrack, a6);

        // Verify positively observed mount-free manifests explicitly serialize MNT1 with count = 0
        // and preserve nestedMountsObserved across restore and retirement round-trips.
        const auto checkMountFreeManifest = [&](std::int64_t intentId) {
            const auto dbPath = QDir(QString::fromStdString(profile.profile().data)).filePath(
                u"generations/"_s + QString::fromStdString(generation.text()) + u"/core.sqlite"_s);
            sqlite3 *raw = nullptr;
            require(sqlite3_open_v2(QFile::encodeName(dbPath).constData(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK,
                "Cannot open Core SQLite to verify MNT1 count=0 manifest");
            const auto closeRaw = qScopeGuard([&] { sqlite3_close(raw); });
            sqlite3_stmt *stmt = nullptr;
            require(sqlite3_prepare_v2(raw, "SELECT manifest FROM ops_rating_publication WHERE intent=?1", -1, &stmt, nullptr) == SQLITE_OK,
                sqlite3_errmsg(raw));
            const auto fin = qScopeGuard([&] { sqlite3_finalize(stmt); });
            require(sqlite3_bind_int64(stmt, 1, intentId) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW,
                "Missing stored manifest for mount-free control");
            const auto *blob = static_cast<const char *>(sqlite3_column_blob(stmt, 0));
            const int blobLen = sqlite3_column_bytes(stmt, 0);
            const QByteArray bytes(blob, blobLen);
            const QByteArray expectedTail("MNT1\0\0\0\0", 8);
            require(bytes.endsWith(expectedTail),
                "Positively observed mount-free manifest did not serialize MNT1 with count = 0");
            auto restored = d::RatingPublicationProof::restore(bytes);
            require(restored.has_value() && restored->nestedMountsObserved && restored->nestedMounts.empty(),
                "Positively observed mount-free manifest did not restore nestedMountsObserved == true");
            restored->retired = true;
            const std::string retiredBytes = restored->manifest();
            const auto restoredRetired = d::RatingPublicationProof::restore(retiredBytes);
            require(retiredBytes.ends_with(std::string_view(expectedTail.constData(), static_cast<std::size_t>(expectedTail.size())))
                && restoredRetired.has_value()
                && restoredRetired->retired && restoredRetired->nestedMountsObserved && restoredRetired->nestedMounts.empty(),
                "Retired mount-free manifest lost MNT1 count = 0 marker");
            QByteArray badTrailing = bytes;
            badTrailing.append('\0');
            require(!d::RatingPublicationProof::restore(badTrailing).has_value(),
                "Manifest restore accepted trailing bytes after MNT1 count = 0");
            QByteArray badMagic = bytes;
            badMagic[badMagic.size() - 8] = 'X';
            require(!d::RatingPublicationProof::restore(badMagic).has_value(),
                "Manifest restore accepted invalid MNT1 extension magic");
        };
        checkMountFreeManifest(plainDelFileIntent);
        checkMountFreeManifest(plainDelDirIntent);

        require(QFile::remove(sameFsDelFile) && QDir(sameFsSub).removeRecursively()
            && QFile::remove(delFile) && QDir(nestedSub).removeRecursively()
            && QFile::remove(plainDelFile) && QDir(plainSub).removeRecursively(),
            "Could not delete control files and subdirectories on mounted volumes and plain root");
    }
    {
        ScanRuntime runtime(profile, generation);
        runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
        require(QTest::qWaitFor([&] {
            for (const auto intentId : {sameFsDelFileIntent, sameFsDelDirIntent,
                                        delFileIntent, delDirIntent,
                                        plainDelFileIntent, plainDelDirIntent}) {
                const auto row = queryIntent(intentId);
                if (row.size() != 1 || row[0][0] != std::string("15") || row[0][1] != std::string("1"))
                    return false;
            }
            return true;
        }, 10000), "Ordinary file or subdirectory deletion on still-mounted or plain volume did not settle ExternalConflict");
        waitRatingIdle(runtime);
        runtime.stop();
    }

    // Exercise Control 5: a new same-filesystem bind mount placed over an ordinary
    // album directory AFTER preparation (MNT1 count = 0) must defer intact 85 & 87
    // ratings as (0, 0) rather than mistaking the covering mount for deletion, and
    // settle cleanly once the covering bind mount is unmounted.
    {
        const QString coveredAlbum = library + u"/plain-covered"_s;
        const QString coverSource = rootArea + u"/unrelated-samefs-cover"_s;
        require(QDir().mkpath(coveredAlbum) && QDir().mkpath(coverSource),
            "Could not create directories for post-preparation covering bind-mount regression");
        {
            QFile readme(coverSource + u"/README.txt"_s);
            require(readme.open(QIODevice::WriteOnly) && readme.write("unrelated same-fs cover") > 0,
                "Could not write cover README.txt");
        }
        const auto covMatch = makeNestedRated(coveredAlbum, u"cov-match.flac"_s, "Covered Match", "1");
        const auto covPub = makeNestedRated(coveredAlbum, u"cov-pub.flac"_s, "Covered Pub", "2");
        const auto covMatchDigest = digest(covMatch);
        {
            ScanRuntime runtime(profile, generation);
            runtime.scan(library);
            runtime.stop();
        }
        std::int64_t covMatchIntent = 0, covPubIntent = 0;
        std::string covMatchAttempt, covPubAttempt;
        QByteArray covPubDigest, covPubBackupDigest;
        QByteArray covMatchManifest;
        std::string covPubManifest;
        QString covPubBackupPath;
        {
            auto writer = open(path, d::DomainOpen::ExistingPair);
            covMatchIntent = stageNoOp(*writer, covMatch, covMatchAttempt);

            const auto pOut = take(submit<d::CoreCommandOutcome>(*writer,
                ratingCommand(corePath, covPub, id("edit"), 87)));
            covPubIntent = pOut.ratingTargets.front().id;
            covPubAttempt = id("edit");
            take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{covPubAttempt,
                d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, covPubIntent, {}}, {}}));
            auto pStage = muzaiten::scanner::prepareCoreRatingMirror(corePath, covPubIntent, covPubAttempt, stageRoot.toStdString());
            require(pStage.has_value(), "Could not prepare post-prep-cover 87 mirror");
            auto pPub = muzaiten::scanner::RatingFilePublication::prepare(*pStage);
            require(pPub.has_value() && pPub->hasStage(), "Expected staged manifest for post-prep-cover 87");
            covPubManifest = pPub->manifest();
            const auto restoredCovPub = d::RatingPublicationProof::restore(covPubManifest);
            require(restoredCovPub.has_value() && restoredCovPub->nestedMountsObserved
                && restoredCovPub->nestedMounts.empty(),
                "Expected MNT1 count=0 manifest on ordinary album before covering bind mount");
            covPubBackupPath = QFile::decodeName(pPub->originalBackupPath().c_str());
            take(await<d::CoreResult<void>>([&](auto reply) {
                take(writer->recordRatingJournal(writer->aliveToken(), pStage->claim(), covPubManifest, std::move(reply)));
            }));
            require(pPub->publish() == muzaiten::scanner::RatingFilePublication::State::Published,
                "Could not publish post-prep-cover 87 fixture");
            covPubDigest = digest(covPub);
            covPubBackupDigest = digest(covPubBackupPath);
        }
        {
            const auto dbPath = QDir(QString::fromStdString(profile.profile().data)).filePath(
                u"generations/"_s + QString::fromStdString(generation.text()) + u"/core.sqlite"_s);
            sqlite3 *raw = nullptr;
            require(sqlite3_open_v2(QFile::encodeName(dbPath).constData(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK,
                "Cannot open Core SQLite to inspect covering-mount manifest");
            const auto closeRaw = qScopeGuard([&] { sqlite3_close(raw); });
            sqlite3_stmt *stmt = nullptr;
            require(sqlite3_prepare_v2(raw, "SELECT manifest FROM ops_rating_publication WHERE intent=?1", -1, &stmt, nullptr) == SQLITE_OK,
                sqlite3_errmsg(raw));
            const auto fin = qScopeGuard([&] { sqlite3_finalize(stmt); });
            require(sqlite3_bind_int64(stmt, 1, covMatchIntent) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW,
                "Missing stored manifest for post-prep-cover 85");
            covMatchManifest = QByteArray(static_cast<const char *>(sqlite3_column_blob(stmt, 0)),
                sqlite3_column_bytes(stmt, 0));
            const QByteArray expectedTail("MNT1\0\0\0\0", 8);
            require(covMatchManifest.endsWith(expectedTail)
                && covPubManifest.ends_with(std::string_view(expectedTail.constData(), static_cast<std::size_t>(expectedTail.size()))),
                "Ordinary album manifests did not carry MNT1 count=0 before covering bind mount");
        }

        bool coverMounted = false;
        const auto unmountCover = qScopeGuard([&] {
            if (coverMounted) umount2(QFile::encodeName(coveredAlbum).constData(), 0);
        });
        require(mount(QFile::encodeName(coverSource).constData(), QFile::encodeName(coveredAlbum).constData(),
            nullptr, MS_BIND, nullptr) == 0,
            "Could not place same-filesystem bind mount over ordinary album after preparation");
        coverMounted = true;
        {
            struct stat libNow {}, covNow {};
            require(lstat(QFile::encodeName(library).constData(), &libNow) == 0
                && libNow.st_dev == libStat.st_dev && libNow.st_ino == libStat.st_ino
                && lstat(QFile::encodeName(coveredAlbum).constData(), &covNow) == 0
                && covNow.st_dev == libStat.st_dev,
                "Covering bind mount did not stay on same filesystem with unchanged root");
            auto zeroProbe = [](int fd) -> std::optional<d::RatingPublicationProof::DirectoryMountInfo> {
                struct stat st {};
                if (fstat(fd, &st) != 0) return {};
                return d::RatingPublicationProof::DirectoryMountInfo{
                    static_cast<std::uint64_t>(st.st_dev), static_cast<std::uint64_t>(st.st_ino), 0, 0};
            };
            const auto restoredCovMatch = d::RatingPublicationProof::restore(covMatchManifest);
            require(restoredCovMatch.has_value()
                && !restoredCovMatch->scanRootReachable(library.toStdString(),
                    std::to_string(libStat.st_dev), std::to_string(libStat.st_ino))
                && !restoredCovMatch->scanRootReachable(library.toStdString(),
                    std::to_string(libStat.st_dev), std::to_string(libStat.st_ino), {}, zeroProbe),
                "scanRootReachable failed to defer a new same-filesystem bind mount over an album");
        }
        {
            auto writer = open(path, d::DomainOpen::ExistingPair);
            const auto directM = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                take(writer->settleRatingPublication(writer->aliveToken(), covMatchIntent, covMatchAttempt,
                    d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), false));
            });
            const auto directP = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                take(writer->settleRatingPublication(writer->aliveToken(), covPubIntent, covPubAttempt,
                    d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), true));
            });
            require(!directM && directM.error().code == d::CoreErrorCode::StaleRevision
                && !directP && directP.error().code == d::CoreErrorCode::StaleRevision,
                "Direct settlement bypassed covering same-filesystem bind mount over album");
        }
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            waitRatingIdle(runtime);
            const auto mRow = queryIntent(covMatchIntent);
            const auto pRow = queryIntent(covPubIntent);
            require(mRow.size() == 1 && mRow[0][0] == std::string("0") && mRow[0][1] == std::string("0")
                && pRow.size() == 1 && pRow[0][0] == std::string("0") && pRow[0][1] == std::string("0"),
                "Worker recovery finalized ExternalConflict under a newly placed same-fs bind mount");
            runtime.stop();
        }
        require(umount2(QFile::encodeName(coveredAlbum).constData(), 0) == 0,
            "Could not unmount covering same-filesystem bind mount");
        coverMounted = false;
        require(QFileInfo::exists(covPubBackupPath) && digest(covPubBackupPath) == covPubBackupDigest,
            "Deferred covering-mount recovery disturbed underlying side/original");
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            runtime.scan(library);
            require(QTest::qWaitFor([&] {
                const auto mRow = queryIntent(covMatchIntent);
                const auto pRow = queryIntent(covPubIntent);
                return mRow.size() == 1 && mRow[0][0] == std::string("11") && mRow[0][1] == std::string("1")
                    && pRow.size() == 1 && pRow[0][0] == std::string("12") && pRow[0][1] == std::string("1");
            }, 10000), "Unmounting covering bind mount did not settle Matching (11, 1) and Published (12, 1)");
            waitRatingIdle(runtime);
            require(QDir(coveredAlbum).entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                "Recovered album after unmounting covering bind mount did not retire side/original");
            require(digest(covMatch) == covMatchDigest && digest(covPub) == covPubDigest,
                "Recovered album after unmounting covering bind mount altered file digests");
            TagLib::FileRef refM(QFile::encodeName(covMatch).constData(), false);
            TagLib::FileRef refP(QFile::encodeName(covPub).constData(), false);
            require(!refM.isNull() && refM.file()->properties().value("RATING") == TagLib::StringList("85")
                && !refP.isNull() && refP.file()->properties().value("RATING") == TagLib::StringList("87"),
                "Recovered album after unmounting covering bind mount did not preserve RATING 85 and 87");
            runtime.stop();
        }
    }

    // Exercise Control 6: file bind mount at a direct-child locator (library/rated-file-mount.flac)
    // must record the file boundary in MNT1, defer (0, 0) while unmounted (exposing the empty
    // underlying file), and settle Matching (11, 1) cleanly on rebind.
    {
        const QString fileBackingDir = rootArea + u"/file-mount-backing"_s;
        require(QDir().mkpath(fileBackingDir), "Could not create file-mount backing dir");
        const QString backingFlac = makeNestedRated(fileBackingDir, u"source.flac"_s, "File Bind Mount", "1");
        const QString fileMountTarget = library + u"/rated-file-mount.flac"_s;
        {
            QFile emptyTarget(fileMountTarget);
            require(emptyTarget.open(QIODevice::WriteOnly | QIODevice::Truncate),
                "Could not create empty underlying file mount target");
        }
        struct stat underlyingFileStat {}, backingFileStat {};
        require(lstat(QFile::encodeName(fileMountTarget).constData(), &underlyingFileStat) == 0
            && lstat(QFile::encodeName(backingFlac).constData(), &backingFileStat) == 0
            && backingFileStat.st_dev == libStat.st_dev
            && backingFileStat.st_ino != underlyingFileStat.st_ino,
            "File bind-mount fixture did not sit on same filesystem with distinct inode");

        bool fileMounted = false;
        const auto unmountFile = qScopeGuard([&] {
            if (fileMounted) umount2(QFile::encodeName(fileMountTarget).constData(), 0);
        });
        require(mount(QFile::encodeName(backingFlac).constData(), QFile::encodeName(fileMountTarget).constData(),
            nullptr, MS_BIND, nullptr) == 0,
            "Could not bind-mount genuine FLAC over empty regular file at library/rated-file-mount.flac");
        fileMounted = true;
        const auto fileMountDigest = digest(fileMountTarget);
        {
            ScanRuntime runtime(profile, generation);
            runtime.scan(library);
            runtime.stop();
        }
        std::int64_t fileMountIntent = 0;
        std::string fileMountAttempt;
        std::string fileMountManifest;
        {
            auto writer = open(path, d::DomainOpen::ExistingPair);
            const auto mOut = take(submit<d::CoreCommandOutcome>(*writer,
                ratingCommand(corePath, fileMountTarget, id("edit"), 85)));
            fileMountIntent = mOut.ratingTargets.front().id;
            fileMountAttempt = id("edit");
            take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{fileMountAttempt,
                d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, fileMountIntent, {}}, {}}));
            auto mStage = muzaiten::scanner::prepareCoreRatingMirror(corePath, fileMountIntent, fileMountAttempt, stageRoot.toStdString());
            require(mStage.has_value(), "Could not prepare 85 mirror for file bind mount");
            auto mPub = muzaiten::scanner::RatingFilePublication::prepare(*mStage);
            require(mPub.has_value() && !mPub->hasStage(), "Expected no-op manifest for file bind mount 85");
            fileMountManifest = mPub->manifest();
            const auto restored = d::RatingPublicationProof::restore(fileMountManifest);
            require(restored.has_value()
                && restored->nestedMountsObserved
                && restored->nestedMounts.size() == 1
                && restored->nestedMounts.front().relativePath == "rated-file-mount.flac"
                && restored->nestedMounts.front().device == static_cast<std::uint64_t>(backingFileStat.st_dev)
                && restored->nestedMounts.front().inode == static_cast<std::uint64_t>(backingFileStat.st_ino),
                "File bind-mount manifest did not record the final file mount boundary in MNT1");
            take(await<d::CoreResult<void>>([&](auto reply) {
                take(writer->recordRatingJournal(writer->aliveToken(), mStage->claim(), fileMountManifest, std::move(reply)));
            }));

            // Unmount only the file bind mount, exposing the empty regular file underneath.
            require(umount2(QFile::encodeName(fileMountTarget).constData(), 0) == 0,
                "Could not unmount file bind mount");
            fileMounted = false;
            struct stat exposedFileStat {};
            require(lstat(QFile::encodeName(fileMountTarget).constData(), &exposedFileStat) == 0
                && exposedFileStat.st_size == 0
                && exposedFileStat.st_ino == underlyingFileStat.st_ino,
                "Unmounting file bind mount did not expose underlying empty regular file");

            const auto direct = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                take(writer->settleRatingPublication(writer->aliveToken(), fileMountIntent, fileMountAttempt,
                    d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), false));
            });
            require(!direct && direct.error().code == d::CoreErrorCode::StaleRevision,
                "Direct settlement bypassed unmounted file bind mount");

            // Also verify unobserved (legacy/no-statx) direct-child proof defers on exposed empty file.
            auto legacyProof = d::RatingPublicationProof::restore(fileMountManifest);
            require(legacyProof.has_value(), "Could not restore file bind-mount manifest");
            legacyProof->nestedMountsObserved = false;
            legacyProof->nestedMounts.clear();
            require(!legacyProof->scanRootReachable(library.toStdString(),
                    std::to_string(libStat.st_dev), std::to_string(libStat.st_ino)),
                "Unobserved direct-child proof failed to defer on exposed empty file-mount target");
        }
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            waitRatingIdle(runtime);
            const auto row = queryIntent(fileMountIntent);
            require(row.size() == 1 && row[0][0] == std::string("0") && row[0][1] == std::string("0"),
                "Worker recovery finalized ExternalConflict after unmounting file bind mount");
            runtime.stop();
        }
        require(mount(QFile::encodeName(backingFlac).constData(), QFile::encodeName(fileMountTarget).constData(),
            nullptr, MS_BIND, nullptr) == 0,
            "Could not rebind file bind mount");
        fileMounted = true;
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            runtime.scan(library);
            require(QTest::qWaitFor([&] {
                const auto row = queryIntent(fileMountIntent);
                return row.size() == 1 && row[0][0] == std::string("11") && row[0][1] == std::string("1");
            }, 10000), "Rebound file bind mount did not settle Matching (11, 1)");
            waitRatingIdle(runtime);
            require(digest(fileMountTarget) == fileMountDigest,
                "Rebound file bind mount altered file digest");
            TagLib::FileRef ref(QFile::encodeName(fileMountTarget).constData(), false);
            require(!ref.isNull() && ref.file()->properties().value("RATING") == TagLib::StringList("85"),
                "Rebound file bind mount did not preserve RATING 85");
            runtime.stop();
        }
        require(umount2(QFile::encodeName(fileMountTarget).constData(), 0) == 0,
            "Could not clean up file bind mount after settlement");
        fileMounted = false;
    }

    // Exercise Control 7: direct-child statx completeness and deletion/cover controls.
    // When statx supplies no mount IDs, MNT1 must be omitted for direct children;
    // with working statx, MNT1 count=0 is recorded, ordinary deletion settles
    // ExternalConflict (15, 1), and a new post-preparation file bind mount defers (0, 0).
    {
        const QString directPlain = makeNestedRated(library, u"direct-plain.flac"_s, "Direct Plain", "1");
        const QString directNoStatx = makeNestedRated(library, u"direct-nostatx.flac"_s, "Direct NoStatx", "2");
        const QString directCovered = makeNestedRated(library, u"direct-covered.flac"_s, "Direct Covered", "3");
        const QString coverFileSrc = rootArea + u"/direct-cover-src.flac"_s;
        {
            QFile emptyCover(coverFileSrc);
            require(emptyCover.open(QIODevice::WriteOnly | QIODevice::Truncate),
                "Could not create covering file mount source");
        }
        const auto directCoveredDigest = digest(directCovered);
        {
            ScanRuntime runtime(profile, generation);
            runtime.scan(library);
            runtime.stop();
        }

        auto zeroMountIdProbe = [](int fd) -> std::optional<d::RatingPublicationProof::DirectoryMountInfo> {
            struct stat st {};
            if (fstat(fd, &st) != 0) return {};
            return d::RatingPublicationProof::DirectoryMountInfo{
                static_cast<std::uint64_t>(st.st_dev), static_cast<std::uint64_t>(st.st_ino), 0, 0};
        };
        auto fileZeroProbe = [](int fd) -> std::optional<d::RatingPublicationProof::DirectoryMountInfo> {
            struct stat st {};
            if (fstat(fd, &st) != 0) return {};
            if (S_ISREG(st.st_mode)) {
                return d::RatingPublicationProof::DirectoryMountInfo{
                    static_cast<std::uint64_t>(st.st_dev), static_cast<std::uint64_t>(st.st_ino), 0, 0};
            }
            struct statx stx {};
            if (statx(fd, "", AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW, STATX_BASIC_STATS | STATX_MNT_ID, &stx) != 0)
                return {};
            return d::RatingPublicationProof::DirectoryMountInfo{
                static_cast<std::uint64_t>(st.st_dev), static_cast<std::uint64_t>(st.st_ino),
                static_cast<std::uint64_t>(stx.stx_mnt_id), STATX_MNT_ID};
        };
        require(!d::RatingPublicationProof::observeNestedMounts(library.toStdString(), directPlain.toStdString(),
                static_cast<std::uint64_t>(libStat.st_dev), static_cast<std::uint64_t>(libStat.st_ino),
                zeroMountIdProbe).has_value(),
            "observeNestedMounts claimed mount-free on direct child when statx returned zero mount IDs");
        require(!d::RatingPublicationProof::observeNestedMounts(library.toStdString(), directPlain.toStdString(),
                static_cast<std::uint64_t>(libStat.st_dev), static_cast<std::uint64_t>(libStat.st_ino),
                fileZeroProbe).has_value(),
            "observeNestedMounts claimed mount-free on direct child when file statx returned zero mount IDs");

        std::int64_t directPlainIntent = 0, directCoveredIntent = 0;
        std::string directPlainAttempt, directCoveredAttempt;
        {
            auto writer = open(path, d::DomainOpen::ExistingPair);

            // Direct child prepared with zero-mount-ID statx must omit MNT1 (nestedMountsObserved == false).
            const auto nsOut = take(submit<d::CoreCommandOutcome>(*writer,
                ratingCommand(corePath, directNoStatx, id("edit"), 85)));
            const auto nsIntent = nsOut.ratingTargets.front().id;
            const auto nsAttempt = id("edit");
            take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{nsAttempt,
                d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, nsIntent, {}}, {}}));
            auto nsStage = muzaiten::scanner::prepareCoreRatingMirror(corePath, nsIntent, nsAttempt, stageRoot.toStdString());
            require(nsStage.has_value(), "Could not prepare direct-child no-statx 85 mirror");
            auto nsPub = muzaiten::scanner::RatingFilePublication::prepare(*nsStage, zeroMountIdProbe);
            require(nsPub.has_value() && !nsPub->hasStage(), "Expected no-op manifest for direct-child no-statx");
            const std::string nsBytes = nsPub->manifest();
            const auto nsRestored = d::RatingPublicationProof::restore(nsBytes);
            require(nsRestored.has_value() && !nsRestored->nestedMountsObserved && nsRestored->nestedMounts.empty()
                && nsBytes.find("MNT1") == std::string::npos,
                "Direct-child manifest emitted MNT1 when statx returned zero mount IDs");
            take(await<d::CoreResult<void>>([&](auto reply) {
                take(writer->recordRatingJournal(writer->aliveToken(), nsStage->claim(), nsBytes, std::move(reply)));
            }));

            // Direct children prepared with working statx record MNT1 count=0.
            directPlainIntent = stageNoOp(*writer, directPlain, directPlainAttempt);
            directCoveredIntent = stageNoOp(*writer, directCovered, directCoveredAttempt);
            const auto checkDirectMntZero = [&](std::int64_t intentId) {
                const auto dbPath = QDir(QString::fromStdString(profile.profile().data)).filePath(
                    u"generations/"_s + QString::fromStdString(generation.text()) + u"/core.sqlite"_s);
                sqlite3 *raw = nullptr;
                require(sqlite3_open_v2(QFile::encodeName(dbPath).constData(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK,
                    "Cannot open Core SQLite to verify direct-child MNT1 count=0");
                const auto closeRaw = qScopeGuard([&] { sqlite3_close(raw); });
                sqlite3_stmt *stmt = nullptr;
                require(sqlite3_prepare_v2(raw, "SELECT manifest FROM ops_rating_publication WHERE intent=?1", -1, &stmt, nullptr) == SQLITE_OK,
                    sqlite3_errmsg(raw));
                const auto fin = qScopeGuard([&] { sqlite3_finalize(stmt); });
                require(sqlite3_bind_int64(stmt, 1, intentId) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW,
                    "Missing stored manifest for direct-child control");
                const QByteArray bytes(static_cast<const char *>(sqlite3_column_blob(stmt, 0)),
                    sqlite3_column_bytes(stmt, 0));
                const QByteArray expectedTail("MNT1\0\0\0\0", 8);
                const auto restored = d::RatingPublicationProof::restore(bytes);
                require(bytes.endsWith(expectedTail) && restored.has_value()
                    && restored->nestedMountsObserved && restored->nestedMounts.empty(),
                    "Working-statx direct child did not serialize MNT1 count=0");
            };
            checkDirectMntZero(directPlainIntent);
            checkDirectMntZero(directCoveredIntent);

            require(QFile::remove(directPlain), "Could not delete direct-plain.flac control");
        }

        bool directCoverMounted = false;
        const auto unmountDirectCover = qScopeGuard([&] {
            if (directCoverMounted) umount2(QFile::encodeName(directCovered).constData(), 0);
        });
        require(mount(QFile::encodeName(coverFileSrc).constData(), QFile::encodeName(directCovered).constData(),
            nullptr, MS_BIND, nullptr) == 0,
            "Could not place new file bind mount over direct-covered.flac after preparation");
        directCoverMounted = true;
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            require(QTest::qWaitFor([&] {
                const auto row = queryIntent(directPlainIntent);
                return row.size() == 1 && row[0][0] == std::string("15") && row[0][1] == std::string("1");
            }, 10000), "Ordinary direct-child deletion with MNT1 count=0 did not settle ExternalConflict (15, 1)");
            waitRatingIdle(runtime);
            const auto covRow = queryIntent(directCoveredIntent);
            require(covRow.size() == 1 && covRow[0][0] == std::string("0") && covRow[0][1] == std::string("0"),
                "Worker recovery finalized ExternalConflict under a newly placed direct-child file bind mount");
            runtime.stop();
        }
        require(umount2(QFile::encodeName(directCovered).constData(), 0) == 0,
            "Could not unmount direct-child covering file bind mount");
        directCoverMounted = false;
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            runtime.scan(library);
            require(QTest::qWaitFor([&] {
                const auto covRow = queryIntent(directCoveredIntent);
                return covRow.size() == 1 && covRow[0][0] == std::string("11") && covRow[0][1] == std::string("1");
            }, 10000), "Unmounting direct-child covering file bind mount did not settle Matching (11, 1)");
            waitRatingIdle(runtime);
            require(digest(directCovered) == directCoveredDigest,
                "Direct-child covering mount recovery altered file digest");
            runtime.stop();
        }
    }

    // Exercise Control 8: surviving album inode moved under a reorganized library
    // directory must still detect a newly introduced file bind mount over
    // album/rated.flac, defer (0, 0) for both 85 and 87, and settle cleanly once
    // unmounted.
    {
        const QString reorgRoot = rootArea + u"/reorg-leaf-mount-root"_s;
        const QString reorgOld = rootArea + u"/reorg-leaf-mount-old"_s;
        const QString reorgAlbum = reorgRoot + u"/album"_s;
        const QString emptyCoverSrc = rootArea + u"/reorg-empty-cover.flac"_s;
        require(QDir().mkpath(reorgAlbum), "Could not create reorganized-root file-mount directory");
        {
            QFile empty(emptyCoverSrc);
            require(empty.open(QIODevice::WriteOnly | QIODevice::Truncate),
                "Could not create empty regular file for reorganized-root cover mount");
        }
        const auto reorgMatch = makeNestedRated(reorgAlbum, u"match.flac"_s, "Reorg Leaf Match", "1");
        const auto reorgPub = makeNestedRated(reorgAlbum, u"pub.flac"_s, "Reorg Leaf Pub", "2");
        const auto reorgMatchDigest = digest(reorgMatch);
        struct stat origRootStat {}, origAlbumStat {};
        require(lstat(QFile::encodeName(reorgRoot).constData(), &origRootStat) == 0
            && lstat(QFile::encodeName(reorgAlbum).constData(), &origAlbumStat) == 0,
            "Could not stat initial reorganized-root fixtures");
        {
            ScanRuntime runtime(profile, generation);
            runtime.scan(reorgRoot);
            runtime.stop();
        }
        std::int64_t reorgMatchIntent = 0, reorgPubIntent = 0;
        std::string reorgMatchAttempt, reorgPubAttempt;
        QByteArray reorgPubDigest, reorgPubBackupDigest, reorgMatchManifest;
        std::string reorgPubManifest;
        QString reorgPubBackupPath;
        {
            auto writer = open(path, d::DomainOpen::ExistingPair);
            reorgMatchIntent = stageNoOp(*writer, reorgMatch, reorgMatchAttempt);

            const auto pOut = take(submit<d::CoreCommandOutcome>(*writer,
                ratingCommand(corePath, reorgPub, id("edit"), 87)));
            reorgPubIntent = pOut.ratingTargets.front().id;
            reorgPubAttempt = id("edit");
            take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{reorgPubAttempt,
                d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, reorgPubIntent, {}}, {}}));
            auto pStage = muzaiten::scanner::prepareCoreRatingMirror(corePath, reorgPubIntent, reorgPubAttempt, stageRoot.toStdString());
            require(pStage.has_value(), "Could not prepare reorganized-root 87 mirror");
            auto pPub = muzaiten::scanner::RatingFilePublication::prepare(*pStage);
            require(pPub.has_value() && pPub->hasStage(), "Expected staged manifest for reorganized-root 87");
            reorgPubManifest = pPub->manifest();
            reorgPubBackupPath = QFile::decodeName(pPub->originalBackupPath().c_str());
            take(await<d::CoreResult<void>>([&](auto reply) {
                take(writer->recordRatingJournal(writer->aliveToken(), pStage->claim(), reorgPubManifest, std::move(reply)));
            }));
            require(pPub->publish() == muzaiten::scanner::RatingFilePublication::State::Published,
                "Could not publish reorganized-root 87 fixture");
            reorgPubDigest = digest(reorgPub);
            reorgPubBackupDigest = digest(reorgPubBackupPath);
        }
        {
            const auto dbPath = QDir(QString::fromStdString(profile.profile().data)).filePath(
                u"generations/"_s + QString::fromStdString(generation.text()) + u"/core.sqlite"_s);
            sqlite3 *raw = nullptr;
            require(sqlite3_open_v2(QFile::encodeName(dbPath).constData(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK,
                "Cannot open Core SQLite for reorganized-root manifest check");
            const auto closeRaw = qScopeGuard([&] { sqlite3_close(raw); });
            sqlite3_stmt *stmt = nullptr;
            require(sqlite3_prepare_v2(raw, "SELECT manifest FROM ops_rating_publication WHERE intent=?1", -1, &stmt, nullptr) == SQLITE_OK,
                sqlite3_errmsg(raw));
            const auto fin = qScopeGuard([&] { sqlite3_finalize(stmt); });
            require(sqlite3_bind_int64(stmt, 1, reorgMatchIntent) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW,
                "Missing stored manifest for reorganized-root 85");
            reorgMatchManifest = QByteArray(static_cast<const char *>(sqlite3_column_blob(stmt, 0)),
                sqlite3_column_bytes(stmt, 0));
            const QByteArray expectedTail("MNT1\0\0\0\0", 8);
            require(reorgMatchManifest.endsWith(expectedTail)
                && reorgPubManifest.ends_with(std::string_view(expectedTail.constData(), static_cast<std::size_t>(expectedTail.size()))),
                "Expected MNT1 count=0 manifests before root reorganization");
        }

        // Replace reorgRoot with a brand-new directory and move original album into it.
        require(QDir().rename(reorgRoot, reorgOld)
            && QDir().mkdir(reorgRoot)
            && QDir().rename(reorgOld + u"/album"_s, reorgAlbum),
            "Could not reorganize root while preserving album inode");
        struct stat newRootStat {}, movedAlbumStat {};
        require(lstat(QFile::encodeName(reorgRoot).constData(), &newRootStat) == 0
            && lstat(QFile::encodeName(reorgAlbum).constData(), &movedAlbumStat) == 0
            && newRootStat.st_ino != origRootStat.st_ino
            && movedAlbumStat.st_dev == origAlbumStat.st_dev
            && movedAlbumStat.st_ino == origAlbumStat.st_ino,
            "Root reorganization did not replace root inode while preserving album inode");

        bool reorgMatchMounted = false, reorgPubMounted = false;
        const auto unmountReorg = qScopeGuard([&] {
            if (reorgMatchMounted) umount2(QFile::encodeName(reorgMatch).constData(), 0);
            if (reorgPubMounted) umount2(QFile::encodeName(reorgPub).constData(), 0);
        });
        require(mount(QFile::encodeName(emptyCoverSrc).constData(), QFile::encodeName(reorgMatch).constData(),
            nullptr, MS_BIND, nullptr) == 0
            && mount(QFile::encodeName(emptyCoverSrc).constData(), QFile::encodeName(reorgPub).constData(),
                nullptr, MS_BIND, nullptr) == 0,
            "Could not bind-mount empty file over album tracks under reorganized root");
        reorgMatchMounted = true;
        reorgPubMounted = true;

        {
            const auto proofM = d::RatingPublicationProof::restore(reorgMatchManifest);
            const auto proofP = d::RatingPublicationProof::restore(reorgPubManifest);
            require(proofM.has_value() && proofP.has_value()
                && !proofM->scanRootReachable(reorgRoot.toStdString(),
                    std::to_string(origRootStat.st_dev), std::to_string(origRootStat.st_ino))
                && !proofP->scanRootReachable(reorgRoot.toStdString(),
                    std::to_string(origRootStat.st_dev), std::to_string(origRootStat.st_ino)),
                "Surviving album inode under reorganized root bypassed file bind-mount detection");
        }
        {
            auto writer = open(path, d::DomainOpen::ExistingPair);
            const auto directM = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                take(writer->settleRatingPublication(writer->aliveToken(), reorgMatchIntent, reorgMatchAttempt,
                    d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), false));
            });
            const auto directP = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                take(writer->settleRatingPublication(writer->aliveToken(), reorgPubIntent, reorgPubAttempt,
                    d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), true));
            });
            require(!directM && directM.error().code == d::CoreErrorCode::StaleRevision
                && !directP && directP.error().code == d::CoreErrorCode::StaleRevision,
                "Direct settlement bypassed file bind mount under reorganized root");
        }
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            waitRatingIdle(runtime);
            const auto mRow = queryIntent(reorgMatchIntent);
            const auto pRow = queryIntent(reorgPubIntent);
            require(mRow.size() == 1 && mRow[0][0] == std::string("0") && mRow[0][1] == std::string("0")
                && pRow.size() == 1 && pRow[0][0] == std::string("0") && pRow[0][1] == std::string("0"),
                "Worker finalized ExternalConflict under file bind mount on reorganized root");
            runtime.stop();
        }
        require(umount2(QFile::encodeName(reorgMatch).constData(), 0) == 0
            && umount2(QFile::encodeName(reorgPub).constData(), 0) == 0,
            "Could not unmount file bind mounts under reorganized root");
        reorgMatchMounted = false;
        reorgPubMounted = false;
        require(QFileInfo::exists(reorgPubBackupPath) && digest(reorgPubBackupPath) == reorgPubBackupDigest,
            "Deferred reorganized-root recovery disturbed side/original");
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            runtime.scan(reorgRoot);
            require(QTest::qWaitFor([&] {
                const auto mRow = queryIntent(reorgMatchIntent);
                const auto pRow = queryIntent(reorgPubIntent);
                return mRow.size() == 1 && mRow[0][0] == std::string("11") && mRow[0][1] == std::string("1")
                    && pRow.size() == 1 && pRow[0][0] == std::string("12") && pRow[0][1] == std::string("1");
            }, 10000), "Unmounting reorganized-root file bind mounts did not settle Matching (11, 1) and Published (12, 1)");
            waitRatingIdle(runtime);
            require(QDir(reorgAlbum).entryList({u".muzaiten-rating-edit_*"_s}, QDir::Dirs | QDir::Hidden).isEmpty(),
                "Recovered reorganized-root Published journal did not retire side/original");
            require(digest(reorgMatch) == reorgMatchDigest && digest(reorgPub) == reorgPubDigest,
                "Recovered reorganized-root files altered digests");
            TagLib::FileRef refM(QFile::encodeName(reorgMatch).constData(), false);
            TagLib::FileRef refP(QFile::encodeName(reorgPub).constData(), false);
            require(!refM.isNull() && refM.file()->properties().value("RATING") == TagLib::StringList("85")
                && !refP.isNull() && refP.file()->properties().value("RATING") == TagLib::StringList("87"),
                "Recovered reorganized-root files did not preserve RATING 85 and 87");
            runtime.stop();
        }
    }

    // Exercise Control 9: unmounting a file bind mount over ANOTHER playable FLAC
    // at a direct-child locator must defer (0, 0) for journals without mount
    // observations (both stripped pre-MNT1 legacy manifests AND zero-mount-ID
    // preparation), settle Matching (11, 1) cleanly on rebind, and preserve
    // ordinary deletion on unobserved paths and replacement on MNT1 count=0 paths.
    {
        const QString backingDir = rootArea + u"/playable-over-playable-backing"_s;
        require(QDir().mkpath(backingDir), "Could not create playable-over-playable backing dir");
        const QString flacA1 = makeNestedRated(backingDir, u"a-legacy.flac"_s, "Bind Source Legacy", "1");
        const QString flacA2 = makeNestedRated(backingDir, u"a-nostatx.flac"_s, "Bind Source NoStatx", "2");
        const QString targetLegacy = makeNestedRated(library, u"unobs-legacy-playable.flac"_s, "Underlying B1", "3");
        const QString targetNoStatx = makeNestedRated(library, u"unobs-nostatx-playable.flac"_s, "Underlying B2", "4");
        const QString unobsDelTarget = makeNestedRated(library, u"unobs-direct-del.flac"_s, "Unobs Direct Del", "5");
        const QString obsReplTarget = makeNestedRated(library, u"obs-direct-repl.flac"_s, "Obs Direct Repl", "6");
        const QString obsReplSource = makeNestedRated(backingDir, u"obs-repl-new.flac"_s, "Obs Repl New", "7");

        struct stat b1Stat {}, b2Stat {};
        require(lstat(QFile::encodeName(targetLegacy).constData(), &b1Stat) == 0
            && lstat(QFile::encodeName(targetNoStatx).constData(), &b2Stat) == 0,
            "Could not stat underlying playable FLAC mount targets");
        bool legMounted = false, nsMounted = false;
        const auto unmountPlayable = qScopeGuard([&] {
            if (legMounted) umount2(QFile::encodeName(targetLegacy).constData(), 0);
            if (nsMounted) umount2(QFile::encodeName(targetNoStatx).constData(), 0);
        });
        require(mount(QFile::encodeName(flacA1).constData(), QFile::encodeName(targetLegacy).constData(),
            nullptr, MS_BIND, nullptr) == 0
            && mount(QFile::encodeName(flacA2).constData(), QFile::encodeName(targetNoStatx).constData(),
                nullptr, MS_BIND, nullptr) == 0,
            "Could not bind-mount playable FLAC A over playable FLAC B");
        legMounted = true;
        nsMounted = true;
        const auto a1Digest = digest(targetLegacy);
        const auto a2Digest = digest(targetNoStatx);
        {
            ScanRuntime runtime(profile, generation);
            runtime.scan(library);
            runtime.stop();
        }
        auto zeroMountIdProbe = [](int fd) -> std::optional<d::RatingPublicationProof::DirectoryMountInfo> {
            struct stat st {};
            if (fstat(fd, &st) != 0) return {};
            return d::RatingPublicationProof::DirectoryMountInfo{
                static_cast<std::uint64_t>(st.st_dev), static_cast<std::uint64_t>(st.st_ino), 0, 0};
        };
        std::int64_t legIntent = 0, nsIntent = 0, unobsDelIntent = 0, obsReplIntent = 0;
        std::string legAttempt, nsAttempt, unobsDelAttempt, obsReplAttempt;
        {
            auto writer = open(path, d::DomainOpen::ExistingPair);

            // Stripped pre-MNT1 legacy manifest on bind-mounted playable FLAC.
            {
                const auto out = take(submit<d::CoreCommandOutcome>(*writer,
                    ratingCommand(corePath, targetLegacy, id("edit"), 85)));
                legIntent = out.ratingTargets.front().id;
                legAttempt = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{legAttempt,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, legIntent, {}}, {}}));
                auto stage = muzaiten::scanner::prepareCoreRatingMirror(corePath, legIntent, legAttempt, stageRoot.toStdString());
                require(stage.has_value(), "Could not prepare legacy playable-over-playable mirror");
                auto pub = muzaiten::scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value() && !pub->hasStage(), "Expected no-op manifest for legacy playable-over-playable");
                auto restored = d::RatingPublicationProof::restore(pub->manifest());
                require(restored.has_value() && restored->nestedMountsObserved,
                    "Expected MNT1 before stripping legacy playable-over-playable manifest");
                restored->nestedMountsObserved = false;
                restored->nestedMounts.clear();
                const std::string stripped = restored->manifest();
                require(stripped.find("MNT1") == std::string::npos,
                    "Stripped legacy manifest still contained MNT1");
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), stripped, std::move(reply)));
                }));
            }

            // Zero-mount-ID preparation on bind-mounted playable FLAC.
            {
                const auto out = take(submit<d::CoreCommandOutcome>(*writer,
                    ratingCommand(corePath, targetNoStatx, id("edit"), 85)));
                nsIntent = out.ratingTargets.front().id;
                nsAttempt = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{nsAttempt,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, nsIntent, {}}, {}}));
                auto stage = muzaiten::scanner::prepareCoreRatingMirror(corePath, nsIntent, nsAttempt, stageRoot.toStdString());
                require(stage.has_value(), "Could not prepare no-statx playable-over-playable mirror");
                auto pub = muzaiten::scanner::RatingFilePublication::prepare(*stage, zeroMountIdProbe);
                require(pub.has_value() && !pub->hasStage(), "Expected no-op manifest for no-statx playable-over-playable");
                const std::string nsBytes = pub->manifest();
                const auto nsRestored = d::RatingPublicationProof::restore(nsBytes);
                require(nsRestored.has_value() && !nsRestored->nestedMountsObserved && nsBytes.find("MNT1") == std::string::npos,
                    "Zero-mount-ID preparation emitted MNT1 on playable-over-playable bind mount");
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), nsBytes, std::move(reply)));
                }));
            }

            // Ordinary deletion control on unobserved direct child.
            {
                const auto out = take(submit<d::CoreCommandOutcome>(*writer,
                    ratingCommand(corePath, unobsDelTarget, id("edit"), 85)));
                unobsDelIntent = out.ratingTargets.front().id;
                unobsDelAttempt = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{unobsDelAttempt,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, unobsDelIntent, {}}, {}}));
                auto stage = muzaiten::scanner::prepareCoreRatingMirror(corePath, unobsDelIntent, unobsDelAttempt, stageRoot.toStdString());
                require(stage.has_value(), "Could not prepare unobserved deletion control");
                auto pub = muzaiten::scanner::RatingFilePublication::prepare(*stage, zeroMountIdProbe);
                require(pub.has_value() && !pub->hasStage(), "Expected no-op manifest for unobserved deletion control");
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
            }

            // Ordinary replacement control on fully observed MNT1 count=0 direct child.
            obsReplIntent = stageNoOp(*writer, obsReplTarget, obsReplAttempt);

            // Unmount both playable file bind mounts, exposing the distinct playable FLAC B underneath.
            require(umount2(QFile::encodeName(targetLegacy).constData(), 0) == 0
                && umount2(QFile::encodeName(targetNoStatx).constData(), 0) == 0,
                "Could not unmount playable-over-playable file bind mounts");
            legMounted = false;
            nsMounted = false;
            struct stat exp1 {}, exp2 {};
            require(lstat(QFile::encodeName(targetLegacy).constData(), &exp1) == 0 && exp1.st_ino == b1Stat.st_ino
                && lstat(QFile::encodeName(targetNoStatx).constData(), &exp2) == 0 && exp2.st_ino == b2Stat.st_ino,
                "Unmounting playable file bind mounts did not expose underlying playable FLACs");
            {
                const int fd1 = ::open(QFile::encodeName(targetLegacy).constData(), O_RDONLY | O_CLOEXEC);
                const int fd2 = ::open(QFile::encodeName(targetNoStatx).constData(), O_RDONLY | O_CLOEXEC);
                const auto closeBoth = qScopeGuard([&] { if (fd1 >= 0) close(fd1); if (fd2 >= 0) close(fd2); });
                require(fd1 >= 0 && fd2 >= 0
                    && d::RatingPublicationProof::hasDecodableAudioFrame(fd1, "b1.flac")
                    && d::RatingPublicationProof::hasDecodableAudioFrame(fd2, "b2.flac"),
                    "Exposed underlying FLACs were not decodable");
            }
            require(QFile::remove(unobsDelTarget)
                && std::rename(QFile::encodeName(obsReplSource).constData(),
                    QFile::encodeName(obsReplTarget).constData()) == 0,
                "Could not execute unobserved deletion and observed replacement controls");

            const auto directLeg = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                take(writer->settleRatingPublication(writer->aliveToken(), legIntent, legAttempt,
                    d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), false));
            });
            const auto directNs = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                take(writer->settleRatingPublication(writer->aliveToken(), nsIntent, nsAttempt,
                    d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), false));
            });
            require(!directLeg && directLeg.error().code == d::CoreErrorCode::StaleRevision
                && !directNs && directNs.error().code == d::CoreErrorCode::StaleRevision,
                "Direct settlement committed ExternalConflict on unobserved exposed playable FLAC");
        }
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            require(QTest::qWaitFor([&] {
                const auto delRow = queryIntent(unobsDelIntent);
                const auto replRow = queryIntent(obsReplIntent);
                return delRow.size() == 1 && delRow[0][0] == std::string("15") && delRow[0][1] == std::string("1")
                    && replRow.size() == 1 && replRow[0][0] == std::string("15") && replRow[0][1] == std::string("1");
            }, 10000), "Unobserved deletion or fully-observed replacement control did not settle ExternalConflict (15, 1)");
            waitRatingIdle(runtime);
            const auto legRow = queryIntent(legIntent);
            const auto nsRow = queryIntent(nsIntent);
            require(legRow.size() == 1 && legRow[0][0] == std::string("0") && legRow[0][1] == std::string("0")
                && nsRow.size() == 1 && nsRow[0][0] == std::string("0") && nsRow[0][1] == std::string("0"),
                "Worker finalized ExternalConflict on unmounted playable-over-playable file bind mount");
            runtime.stop();
        }
        require(mount(QFile::encodeName(flacA1).constData(), QFile::encodeName(targetLegacy).constData(),
            nullptr, MS_BIND, nullptr) == 0
            && mount(QFile::encodeName(flacA2).constData(), QFile::encodeName(targetNoStatx).constData(),
                nullptr, MS_BIND, nullptr) == 0,
            "Could not rebind playable FLAC A over FLAC B");
        legMounted = true;
        nsMounted = true;
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            runtime.scan(library);
            require(QTest::qWaitFor([&] {
                const auto legRow = queryIntent(legIntent);
                const auto nsRow = queryIntent(nsIntent);
                return legRow.size() == 1 && legRow[0][0] == std::string("11") && legRow[0][1] == std::string("1")
                    && nsRow.size() == 1 && nsRow[0][0] == std::string("11") && nsRow[0][1] == std::string("1");
            }, 10000), "Rebinding playable-over-playable mounts did not settle Matching (11, 1)");
            waitRatingIdle(runtime);
            require(digest(targetLegacy) == a1Digest && digest(targetNoStatx) == a2Digest,
                "Rebound playable-over-playable recovery altered file digests");
            runtime.stop();
        }
        require(umount2(QFile::encodeName(targetLegacy).constData(), 0) == 0
            && umount2(QFile::encodeName(targetNoStatx).constData(), 0) == 0,
            "Could not clean up playable-over-playable file bind mounts");
        legMounted = false;
        nsMounted = false;
    }

    // Exercise Control 10: confirmed-sibling fallback with cleared target root
    // identity and removed ops_binding_root must fail closed when recovery lacks
    // statx mount IDs and a same-FS covering bind mount hides the album (or leaf
    // file), then settle cleanly once unmounted.
    {
        const QString sibAlbum = library + u"/sibling-fallback-album"_s;
        const QString sibCoverDir = rootArea + u"/sibling-fallback-cover"_s;
        const QString sibLeafCoverFile = rootArea + u"/sibling-leaf-cover.flac"_s;
        require(QDir().mkpath(sibAlbum) && QDir().mkpath(sibCoverDir),
            "Could not create sibling-fallback regression directories");
        {
            QFile readme(sibCoverDir + u"/README.txt"_s);
            require(readme.open(QIODevice::WriteOnly) && readme.write("same-fs cover readme") > 0,
                "Could not write sibling-fallback cover README.txt");
            QFile leafCover(sibLeafCoverFile);
            require(leafCover.open(QIODevice::WriteOnly | QIODevice::Truncate),
                "Could not create sibling-fallback leaf cover file");
        }
        const QString sibTrack = makeNestedRated(sibAlbum, u"rated.flac"_s, "Sibling Fallback Track", "1");
        const auto sibTrackDigest = digest(sibTrack);
        {
            ScanRuntime runtime(profile, generation);
            runtime.scan(library);
            runtime.stop();
        }
        std::int64_t sibIntent = 0;
        std::string sibAttempt;
        QByteArray sibManifest;
        {
            auto writer = open(path, d::DomainOpen::ExistingPair);
            sibIntent = stageNoOp(*writer, sibTrack, sibAttempt);
        }
        {
            const auto dbPath = QDir(QString::fromStdString(profile.profile().data)).filePath(
                u"generations/"_s + QString::fromStdString(generation.text()) + u"/core.sqlite"_s);
            sqlite3 *raw = nullptr;
            require(sqlite3_open_v2(QFile::encodeName(dbPath).constData(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK,
                "Cannot open Core SQLite to construct partial historical sibling-fallback state");
            const auto closeRaw = qScopeGuard([&] { sqlite3_close(raw); });
            sqlite3_stmt *stmt = nullptr;
            require(sqlite3_prepare_v2(raw, "SELECT manifest FROM ops_rating_publication WHERE intent=?1", -1, &stmt, nullptr) == SQLITE_OK,
                sqlite3_errmsg(raw));
            const auto fin = qScopeGuard([&] { sqlite3_finalize(stmt); });
            require(sqlite3_bind_int64(stmt, 1, sibIntent) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW,
                "Missing stored manifest for sibling-fallback fixture");
            sibManifest = QByteArray(static_cast<const char *>(sqlite3_column_blob(stmt, 0)),
                sqlite3_column_bytes(stmt, 0));
            const QByteArray expectedTail("MNT1\0\0\0\0", 8);
            require(sibManifest.endsWith(expectedTail),
                "Sibling-fallback fixture manifest did not serialize MNT1 count=0");

            // Clear target root_device/root_inode/whole and remove ops_binding_root while keeping
            // the successful scan and host-sibling.flac's root identity.
            char *err = nullptr;
            const auto execSql = [&](const std::string &sql) {
                require(sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, &err) == SQLITE_OK,
                    err ? err : "SQL error preparing sibling-fallback state");
            };
            execSql("UPDATE ops_binding_content SET root_device=NULL, root_inode=NULL, whole=NULL "
                    "WHERE file_rid=(SELECT file_rid FROM ops_rating_intent WHERE intent="
                    + std::to_string(sibIntent) + ")");
            execSql("DELETE FROM ops_binding_root WHERE root=(SELECT root FROM ops_file_root WHERE absolute_path='"
                    + library.toStdString() + "')");
        }

        // First verify leaf-level missing-mount-ID check when album itself is uncovered but file is bind-mounted.
        {
            bool leafMounted = false;
            const auto unmountLeaf = qScopeGuard([&] {
                if (leafMounted) umount2(QFile::encodeName(sibTrack).constData(), 0);
            });
            require(mount(QFile::encodeName(sibLeafCoverFile).constData(), QFile::encodeName(sibTrack).constData(),
                nullptr, MS_BIND, nullptr) == 0,
                "Could not bind-mount leaf cover over sibling-fallback track");
            leafMounted = true;
            auto zeroProbe = [](int fd) -> std::optional<d::RatingPublicationProof::DirectoryMountInfo> {
                struct stat st {};
                if (fstat(fd, &st) != 0) return {};
                return d::RatingPublicationProof::DirectoryMountInfo{
                    static_cast<std::uint64_t>(st.st_dev), static_cast<std::uint64_t>(st.st_ino), 0, 0};
            };
            const std::vector<std::pair<std::string, std::string>> confirmed{
                {std::to_string(libStat.st_dev), std::to_string(libStat.st_ino)}};
            const auto restored = d::RatingPublicationProof::restore(sibManifest);
            require(restored.has_value()
                && !restored->scanRootReachable(library.toStdString(), "", "", confirmed, zeroProbe),
                "Sibling confirmation accepted a leaf file bind mount when recovery lacked statx mount IDs");
            require(umount2(QFile::encodeName(sibTrack).constData(), 0) == 0,
                "Could not unmount sibling-fallback leaf cover");
            leafMounted = false;
        }

        // Cover sibling-fallback-album with a same-filesystem README-only bind mount.
        bool sibCoverMounted = false;
        const auto unmountSibCover = qScopeGuard([&] {
            if (sibCoverMounted) umount2(QFile::encodeName(sibAlbum).constData(), 0);
        });
        require(mount(QFile::encodeName(sibCoverDir).constData(), QFile::encodeName(sibAlbum).constData(),
            nullptr, MS_BIND, nullptr) == 0,
            "Could not cover sibling-fallback-album with same-filesystem README-only bind mount");
        sibCoverMounted = true;

        {
            auto zeroProbe = [](int fd) -> std::optional<d::RatingPublicationProof::DirectoryMountInfo> {
                struct stat st {};
                if (fstat(fd, &st) != 0) return {};
                return d::RatingPublicationProof::DirectoryMountInfo{
                    static_cast<std::uint64_t>(st.st_dev), static_cast<std::uint64_t>(st.st_ino), 0, 0};
            };
            const std::vector<std::pair<std::string, std::string>> confirmed{
                {std::to_string(libStat.st_dev), std::to_string(libStat.st_ino)}};
            const auto restored = d::RatingPublicationProof::restore(sibManifest);
            require(restored.has_value()
                && !restored->scanRootReachable(library.toStdString(), "", "", confirmed)
                && !restored->scanRootReachable(library.toStdString(), "", "", confirmed, zeroProbe),
                "Sibling confirmation accepted covering album bind mount when statx mount IDs were cleared");
        }

        // Run full end-to-end Core + worker recovery with statx mount-ID bits cleared.
        {
            g_stripStatxMountIds.store(true, std::memory_order_relaxed);
            const auto restoreStatx = qScopeGuard([] {
                g_stripStatxMountIds.store(false, std::memory_order_relaxed);
            });
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto direct = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                    take(writer->settleRatingPublication(writer->aliveToken(), sibIntent, sibAttempt,
                        d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), false));
                });
                require(!direct && direct.error().code == d::CoreErrorCode::StaleRevision,
                    "Direct settlement bypassed covering bind mount on sibling confirmation with cleared statx mount IDs");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                waitRatingIdle(runtime);
                const auto row = queryIntent(sibIntent);
                require(row.size() == 1 && row[0][0] == std::string("0") && row[0][1] == std::string("0"),
                    "Worker finalized ExternalConflict on sibling confirmation with cleared statx mount IDs");
                runtime.stop();
            }
        }

        require(umount2(QFile::encodeName(sibAlbum).constData(), 0) == 0,
            "Could not unmount sibling-fallback covering bind mount");
        sibCoverMounted = false;
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            runtime.scan(library);
            require(QTest::qWaitFor([&] {
                const auto row = queryIntent(sibIntent);
                return row.size() == 1 && row[0][0] == std::string("11") && row[0][1] == std::string("1");
            }, 10000), "Unmounting sibling-fallback cover did not settle Matching (11, 1)");
            waitRatingIdle(runtime);
            require(digest(sibTrack) == sibTrackDigest,
                "Recovered sibling-fallback track altered digest");
            TagLib::FileRef ref(QFile::encodeName(sibTrack).constData(), false);
            require(!ref.isNull() && ref.file()->properties().value("RATING") == TagLib::StringList("85"),
                "Recovered sibling-fallback track did not preserve RATING 85");
            runtime.stop();
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    QCoreApplication application(argc, argv);
    sqlite3_auto_extension(reinterpret_cast<void (*)()>(instrument));
    try {
        if (argc == 4 && std::string_view(argv[1]) == "--drop-capture-ack") return dropAck(argv[2], argv[3]);
        if (argc == 4 && std::string_view(argv[1]) == "--drop-binding-ack") return dropBinding(argv[2], argv[3]);
        if (argc == 3 && std::string_view(argv[1]) == "--nested-mount-regression") return nestedMountRegression(argv[2]);
        if (argc == 2 && std::string_view(argv[1]) == "--core-scan") return qualifyScan();
        if (argc == 2 && std::string_view(argv[1]) == "--binding-backlog") return qualifyBindingBacklog();
        if (argc == 2 && std::string_view(argv[1]) == "--binding-root-coverage") return qualifyBindingRootCoverage();
        if (argc == 5 && std::string_view(argv[1]) == "--binding-migration-read") return readBindingMigration(argv);
        if (argc == 3 && std::string_view(argv[1]) == "--file-rating-scan") return scanFileRatings(QString::fromUtf8(argv[2]));
        if (argc == 2 && std::string_view(argv[1]) == "--rating-intents") return qualifyRatingIntents();
        if (argc == 6 && std::string_view(argv[1]) == "--rating-publication-pair")
            return publicationRuntime(argc, argv);
        if (argc == 7 && std::string_view(argv[1]) == "--rating-publication-stale-selection")
            return publicationRuntime(argc, argv);
        if (argc == 8 && std::string_view(argv[1]) == "--rating-publication-followup")
            return publicationRuntime(argc, argv);
        if (argc == 4 && (std::string_view(argv[1]) == "--rating-publication-init"
            || std::string_view(argv[1]) == "--rating-publication-stamp"))
            return publicationRuntime(argc, argv);
        if (argc == 5 && (std::string_view(argv[1]) == "--rating-publication-restart"
            || std::string_view(argv[1]) == "--rating-publication-rescan"
            || std::string_view(argv[1]) == "--rating-publication-authority"
            || std::string_view(argv[1]) == "--rating-publication-capture-only"))
            return publicationRuntime(argc, argv);
        if (argc == 7 && (std::string_view(argv[1]) == "--rating-publication-review"
            || std::string_view(argv[1]) == "--rating-publication-group"))
            return publicationRuntime(argc, argv);
        if ((argc == 6 || argc == 7) && std::string_view(argv[1]) == "--rating-publication-rate")
            return publicationRuntime(argc, argv);
        if (argc == 2 && std::string_view(argv[1]) == "--rating-measure") {
            for (const auto &[files, held] : {std::pair{1u, 0u}, std::pair{64u, 0u}, std::pair{64u, 512u}})
                measureRatingFanout(files, held);
            return 0;
        }
        if (argc == 5 && std::string_view(argv[1]) == "--rating-migration") return ratingMigration(argv);
        if (argc == 6 && std::string_view(argv[1]) == "--crash-rating") return crashRating(argv);
        if (argc == 3 && std::string_view(argv[1]) == "--seed-historical-file") return seedHistoricalFile(QString::fromUtf8(argv[2]));
        if (argc == 3 && std::string_view(argv[1]) == "--read-retained-analysis") return retainedAnalysis(QString::fromUtf8(argv[2]));
        if (argc == 2 && std::string_view(argv[1]) == "--hold-analysis-writer") return holdAnalysisWriter();
        if (argc == 6 && std::string_view(argv[1]) == "--scan-external") return scanExternal(argv);
        if (argc == 6 && std::string_view(argv[1]) == "--scanner-migration") return scannerMigration(argv);
        if (argc == 3 && std::string_view(argv[1]) == "--core-bindings") return qualifyBindings(argv[2]);
        if (argc == 2 && std::string_view(argv[1]) == "--measure") return qualify(20000, 768);
        if (argc > 2 && (std::string_view(argv[1]) == "--migrate" || std::string_view(argv[1]) == "--reopen"))
            return inspect(argc, argv);
        require(argc == 1, "Unexpected source qualification arguments");
        return qualify(250, 96);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
