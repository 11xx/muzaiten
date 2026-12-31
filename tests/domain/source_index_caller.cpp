#include "ProcessCoordinator.h"
#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTestSupport.h"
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

#include "native/Fs.h"
#include "native/Json.h"

#include "scanner/CoreRatingMirror.h"
#include "scanner/FileTagCapture.h"
#include "domain/AudioVerifyLoader.h"
#include "domain/Checkpoint.h"
#include "domain/CheckpointRestore.h"
#include "domain/binding/FileContentProof.h"
#include "domain/binding/LocalBindingRestore.h"

#include <cstdlib>
#include <filesystem>
#include <format>
#include <future>
#include <thread>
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
using namespace std::string_literals;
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

bool setEnvVar(const char *name, std::string_view value)
{
    return ::setenv(name, std::string(value).c_str(), 1) == 0;
}

std::string getEnvVar(const char *name, std::string_view fallback = {})
{
    const char *val = std::getenv(name);
    return val ? std::string(val) : std::string(fallback);
}

bool hasEnvVar(const char *name)
{
    return std::getenv(name) != nullptr;
}

std::string selfExePath()
{
    return std::filesystem::read_symlink("/proc/self/exe").string();
}

std::string joinPath(std::string_view dir, std::string_view rel)
{
    if (rel.empty()) return std::string(dir);
    std::filesystem::path relPath(rel);
    if (relPath.is_absolute()) return relPath.string();
    return (std::filesystem::path(dir) / relPath).string();
}

std::string joinPath(const nt::TempDir &dir, std::string_view rel)
{
    return dir.filePathString(rel);
}

std::string dirPath(const std::string &dir) { return dir; }
std::string dirPath(const nt::TempDir &dir) { return dir.pathString(); }

std::string absPath(std::string_view p)
{
    std::error_code ec;
    const auto abs = std::filesystem::absolute(std::filesystem::path(p), ec);
    return ec ? std::string(p) : abs.lexically_normal().string();
}

std::string parentDir(std::string_view p)
{
    std::error_code ec;
    const auto abs = std::filesystem::absolute(std::filesystem::path(p), ec);
    return (ec ? std::filesystem::path(p) : abs).parent_path().string();
}

std::string fileNameOf(std::string_view p)
{
    return std::filesystem::path(p).filename().string();
}

std::string relativePathOf(std::string_view base, std::string_view target)
{
    return std::filesystem::path(target).lexically_relative(std::filesystem::path(base)).string();
}

bool pathExists(std::string_view p)
{
    std::error_code ec;
    return std::filesystem::exists(std::filesystem::path(p), ec) && !ec;
}

std::int64_t fileSizeOf(std::string_view p)
{
    std::error_code ec;
    const auto sz = std::filesystem::file_size(std::filesystem::path(p), ec);
    return ec ? 0 : static_cast<std::int64_t>(sz);
}

bool mkpath(std::string_view p)
{
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(p), ec);
    return !ec && std::filesystem::is_directory(std::filesystem::path(p), ec);
}

bool mkdirOne(std::string_view p)
{
    std::error_code ec;
    return std::filesystem::create_directory(std::filesystem::path(p), ec) && !ec;
}

bool rmdirOne(std::string_view p)
{
    return ::rmdir(std::string(p).c_str()) == 0;
}

bool removeFile(std::string_view p)
{
    std::error_code ec;
    return std::filesystem::remove(std::filesystem::path(p), ec) && !ec;
}

bool copyFile(std::string_view from, std::string_view to)
{
    std::error_code ec;
    return std::filesystem::copy_file(std::filesystem::path(from), std::filesystem::path(to), ec) && !ec;
}

bool renamePath(std::string_view from, std::string_view to)
{
    std::error_code ec;
    std::filesystem::rename(std::filesystem::path(from), std::filesystem::path(to), ec);
    return !ec;
}

bool removeRecursively(std::string_view p)
{
    std::error_code ec;
    std::filesystem::remove_all(std::filesystem::path(p), ec);
    return !ec;
}

std::vector<std::string> listRatingEditDirs(std::string_view dir)
{
    std::vector<std::string> out;
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(std::filesystem::path(dir), ec)) {
        if (ec) break;
        const auto name = entry.path().filename().string();
        if (name.starts_with(".muzaiten-rating-edit_") && entry.is_directory(ec)) {
            out.push_back(name);
        }
    }
    std::ranges::sort(out);
    return out;
}

std::vector<std::string> listFilesWithPrefix(std::string_view dir, std::string_view prefix)
{
    std::vector<std::string> out;
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(std::filesystem::path(dir), ec)) {
        if (ec) break;
        const auto name = entry.path().filename().string();
        if (name.starts_with(prefix) && entry.is_regular_file(ec)) {
            out.push_back(name);
        }
    }
    std::ranges::sort(out);
    return out;
}

std::vector<std::string> listSubdirs(std::string_view dir)
{
    std::vector<std::string> out;
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(std::filesystem::path(dir), ec)) {
        if (ec) break;
        if (entry.is_directory(ec)) {
            out.push_back(entry.path().filename().string());
        }
    }
    std::ranges::sort(out);
    return out;
}

bool writeAllFile(std::string_view p, std::string_view data)
{
    std::ofstream out(std::filesystem::path(p), std::ios::binary | std::ios::trunc);
    if (!out.is_open()) return false;
    if (!data.empty()) out.write(data.data(), static_cast<std::streamsize>(data.size()));
    out.flush();
    return out.good();
}

std::string joinStrings(const std::vector<std::string> &items, std::string_view sep)
{
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out.append(sep);
        out.append(items[i]);
    }
    return out;
}

template<class T>
T await(auto start)
{
    auto &loop = muzaiten::native::EventLoop::requireCurrent();
    auto reply = std::make_shared<std::optional<T>>();
    auto alive = std::make_shared<std::atomic_bool>(true);
    const auto disarm = nt::makeScopeGuard([alive] { alive->store(false, std::memory_order_relaxed); });
    start([reply, alive, &loop](T value) {
        reply->emplace(std::move(value));
        if (alive->load(std::memory_order_relaxed)) loop.wakeup();
    });
    const auto deadline = Clock::now() + std::chrono::milliseconds(20000);
    while (!*reply) {
        const auto now = Clock::now();
        if (now >= deadline) break;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        loop.runOnce(static_cast<int>(std::min<long long>(remaining, 50)));
    }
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
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(raw.size() * 2);
    for (const unsigned char b : raw) {
        out.push_back(kHex[(b >> 4) & 0x0F]);
        out.push_back(kHex[b & 0x0F]);
    }
    return out;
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
        if (sql.starts_with("UPDATE tracks SET missing") || sql.starts_with("INSERT INTO tracks("))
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
        client.queryValue(client.aliveToken(), [=, caller = std::this_thread::get_id()](AppCore &core) {
            Timings sample{};
            sample.offFrontend = std::this_thread::get_id() != caller;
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
    RuntimeHost runtime(RuntimeHost::Mode::Threaded, [] { return new nt::InertPlayback; });
    CoreClient caller(runtime);
    std::optional<bool> stopped;
    auto stopConn = runtime.stopped.connectScoped(caller.aliveToken(), [&](bool clean) { stopped = clean; });
    const auto close = nt::makeScopeGuard([&] {
        if (!stopped) {
            runtime.shutdown();
            (void)nt::waitFor([&] { return stopped.has_value(); }, 8000);
        }
    });
    runtime.start(profile, generation);
    require(nt::waitFor([&] { return caller.isReady(); }, 20000), "Threaded runtime did not become ready");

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
    require(nt::waitFor([&] { return stopped.has_value(); }, 8000) && *stopped, "Runtime failed to drain");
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
    const auto unblock = nt::makeScopeGuard([&] {
        if (!receiptReleased) resumeReceipt.release();
    });
    auto lost = std::make_unique<muzaiten::native::AliveGuard>();
    bool callback = false;
    take(owner.submit(lost->token(), change, [&](auto) { callback = true; }));
    lost.reset();
    require(nt::waitFor([&] { return atHistoryReceipt.load(); }, 8000),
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

    // Two pairs that exchange partners keep the same number of aliases.
    std::array<std::string, 4> pairs;
    std::ranges::generate(pairs, [] { return id("recording"); });
    std::ranges::sort(pairs);
    const auto aliasStamp = [&] { return take(take(d::CoreStore::open(path.corePath())).sameAsAliasStamp()); };
    const auto joined = [&](std::size_t left, std::size_t right, const std::string &act, std::string_view state = "accepted",
                            std::string_view supersedes = {}) {
        return link(act, origin, pairs[left], "same-as", pairs[right], state, supersedes);
    };
    const auto firstPair = id("link"), secondPair = id("link");
    write(*owner, "alias-pairs", {record(Recording, pairs[0]), record(Recording, pairs[1]), record(Recording, pairs[2]),
        record(Recording, pairs[3]), joined(0, 2, firstPair), joined(1, 3, secondPair)});
    const auto paired = aliasStamp();
    require(paired == aliasStamp(), "Unchanged aliases changed their stamp");
    write(*owner, "alias-pairs-exchanged", {joined(0, 2, id("link"), "retracted", firstPair),
        joined(1, 3, id("link"), "retracted", secondPair), joined(0, 3, id("link")), joined(1, 2, id("link"))});
    require(aliasStamp() != paired, "Recordings that exchanged partners kept the previous alias stamp");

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

// An imported link can name the authority recording before Core holds it.
void referencedAuthorityRecording(d::DomainCoordinator &owner, const std::string &origin)
{
    using enum m::RecordKind;
    const auto resolve = [&](std::string name, std::string outcome, std::string requested, std::string resolved) {
        d::AdmitAuthorityResolution command;
        command.requested = std::move(requested);
        command.outcome = std::move(outcome);
        command.resolved = std::move(resolved);
        command.at = 1;
        take(submit<d::CoreCommandOutcome>(owner, d::CoreCommand{std::move(name), std::move(command), {}}));
    };
    const auto same = "musicbrainz-recording:00000000-0000-4000-8000-000000000031"s;
    const auto old = "musicbrainz-recording:00000000-0000-4000-8000-000000000032"s;
    const auto current = "musicbrainz-recording:00000000-0000-4000-8000-000000000033"s;
    const auto local = id("recording");
    std::vector<d::CatalogueItem> rows{record(Recording, local)};
    for (const auto &key : {same, current})
        rows.push_back(link(id("link"), origin, local, "same-as", m::TypeId::forAuthorityRecord(key).format()));
    write(owner, "referenced-authority", std::move(rows));
    resolve("resolve-referenced", "same", same, same);
    resolve("redirect-to-referenced", "redirect", old, current);
    take(await<d::CoreResult<d::PairedCut>>([&](auto reply) {
        take(owner.readPair({}, [&](const auto &stores, const auto &) -> d::CoreResult<void> {
            const auto group = stores.core.canonical(d::AliasRelation::SameAs, local);
            if (!group) return std::unexpected(group.error());
            for (const auto &key : {same, old, current}) {
                const auto entity = m::TypeId::forAuthorityRecord(key).format();
                const auto held = stores.core.find(entity);
                if (!held) return std::unexpected(held.error());
                if (!*held || std::ranges::find(group->members, entity) == group->members.end())
                    return std::unexpected(d::CoreError{d::CoreErrorCode::Rejected,
                        "A resolved authority recording is not held in its group"});
            }
            return {};
        }, std::move(reply)));
    }));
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

// An imported alias can name a listing before Core holds it.
void canonicalListingArrival(muzaiten::test::ProcessCoordinator &process, const d::HistoryPath &path,
    const std::string &origin)
{
    auto &owner = *process;
    using enum m::RecordKind;
    const auto recording = id("recording");
    auto canonical = id("listing"), held = id("listing");
    if (held < canonical) std::swap(canonical, held);
    write(owner, "unheld-canonical-listing", {record(Recording, recording), listing(held, "alpha"),
        link(id("link"), origin, held, "listing-of", recording),
        link(id("link"), origin, canonical, "same-as", held)});
    require(contains(*owner.sourceIndex(), recording, held) && !contains(*owner.sourceIndex(), recording, canonical),
        "The held listing was not published while its canonical alias was unheld");
    compare(owner, recording);

    write(owner, "held-canonical-listing", {listing(canonical, "alpha")});
    compare(owner, recording);
    require(contains(*owner.sourceIndex(), recording, canonical) && !contains(*owner.sourceIndex(), recording, held),
        "The canonical listing did not replace its alias in the source index");
    verifyReopen(process, path, {recording});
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
    const auto database = (joinPath(std::string(profile.data), "generations/"s
        + std::string(generation.text()) + "/core.sqlite"s));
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
    require(argc >= 4 && setEnvVar("MUZAITEN_STATE_ROOT", argv[2]), "Expected isolated profile and generation");
    const auto generation = take(d::GenerationId::parse(argv[3]));
    denyCoreCommit = hasEnvVar("MZT_TEST_DENY_SOURCE_COMMIT");
    auto owner = timedOpen(StoreGeneration::select().profile(), generation, std::string_view(argv[1]) == "--migrate");
    for (int i = 4; i < argc; ++i) compare(*owner, argv[i]);
    return 0;
}

int readBindingMigration(char **argv)
{
    require(setEnvVar("MUZAITEN_STATE_ROOT", argv[2]), "Expected a private migration profile");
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

std::string media(const std::string &dir, const std::string &name, int frequency = 440)
{
    const auto path = joinPath(dir, name);
    const auto res = nt::runProcess("ffmpeg", {"-v", "error", "-f", "lavfi",
        "-i", "sine=frequency=" + std::to_string(frequency) + ":sample_rate=48000",
        "-t", "0.15", "-threads", "1", "-c:a", "flac", path}, 10000);
    require(res.ok(), "Could not create private audio");
    return path;
}

const std::string beforeCode("00000000-0000-4000-8000-000000000020");
const std::string afterCode("00000000-0000-4000-8000-000000000021");

void retag(const std::string &path, const char *title, const char *position, const std::string &code, bool genre = true)
{
    TagLib::FileRef file(path.c_str(), false);
    require(!file.isNull(), "Could not open private audio for retag");
    TagLib::PropertyMap props;
    props.insert("TITLE", TagLib::String(title, TagLib::String::UTF8));
    props.insert("ALBUM", {TagLib::String("Synthetic Album")});
    props.insert("ARTIST", {TagLib::String("Synthetic Performer")});
    props.insert("ALBUMARTIST", {TagLib::String("Synthetic Album Artist")});
    props.insert("TRACKNUMBER", {TagLib::String(position)});
    props.insert("DISCNUMBER", {TagLib::String("1")});
    if (!code.empty()) props.insert("MUSICBRAINZ_TRACKID", TagLib::String(code.c_str(), TagLib::String::UTF8));
    props.insert("WORK", {TagLib::String("Synthetic Work")});
    props.insert("MUSICBRAINZ_WORKID", {TagLib::String("00000000-0000-4000-8000-000000000023")});
    props.insert("MUSICBRAINZ_RELEASEGROUPID", {TagLib::String("00000000-0000-4000-8000-000000000024")});
    props.insert(genre ? "GENRE" : "OTHER", {TagLib::String("Jazz")});
    require(file.file()->setProperties(props).isEmpty() && file.file()->save(), "Could not write private fixture tags");
}

void stamp(const std::string &path, long nanoseconds)
{
    const timespec times[]{{0, UTIME_OMIT}, {1770012345, nanoseconds}};
    require(utimensat(AT_FDCWD, path.c_str(), times, 0) == 0, "Could not stamp private fixture");
}

struct ScanRuntime {
    muzaiten::native::EventLoop *loop = &muzaiten::native::EventLoop::requireCurrent();
    RuntimeHost host{RuntimeHost::Mode::Threaded, [] { return new nt::InertPlayback; }};
    CoreClient caller{host};
    std::optional<bool> stopped;
    std::vector<ScanOutcome> outcomes;
    std::vector<std::string> committedPaths, notices;
    std::string failure, notice;
    std::vector<muzaiten::native::ScopedConnection> conns;

    ScanRuntime(const StoreGeneration &profile, const d::GenerationId &generation)
    {
        conns.push_back(host.stopped.connectScoped(caller.aliveToken(), [&](bool clean) { stopped = clean; }));
        conns.push_back(host.scanFinished.connectScoped(caller.aliveToken(), [&](ScanOutcome outcome) { outcomes.push_back(outcome); }));
        conns.push_back(host.notice.connectScoped(caller.aliveToken(), [&](const std::string &message, int) {
            notice = message;
            notices.push_back(notice);
        }));
        conns.push_back(host.tracksCommitted.connectScoped(caller.aliveToken(), [&](const std::vector<Track> &tracks) {
            for (const auto &track : tracks) committedPaths.push_back(track.path);
        }));
        conns.push_back(host.startupFailed.connectScoped(caller.aliveToken(), [&](const auto &) { failure = "Runtime startup failed"; }));
        host.start(profile, generation);
        require(nt::waitFor([&] { return caller.isReady() || !failure.empty(); }, 20000)
            && caller.isReady(), "Threaded scan runtime did not become ready");
        waitIdle();
    }
    ~ScanRuntime()
    {
        if (!stopped) {
            host.shutdown();
            (void)nt::waitFor([&] { return stopped.has_value(); }, 8000);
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
            nt::wait(10);
        }
        throw std::runtime_error("Runtime scanner did not drain");
    }
    void stop()
    {
        host.shutdown();
        require(nt::waitFor([&] { return stopped.has_value(); }, 10000) && *stopped,
            "Isolated scan runtime did not stop cleanly");
    }
    ScanOutcome scan(const std::string &root, bool force = false, bool cancel = false, bool enabled = false,
        const std::string &priority = {})
    {
        outcomes.clear();
        committedPaths.clear();
        notices.clear();
        caller.post([root, force, cancel, enabled, priority](AppCore &core) {
            if (enabled) {
                ScanRoot configured;
                configured.path = root;
                configured.name = "Fixture source";
                if (!core.database()->saveScanRoot(configured)) return;
                core.scanService()->scanEnabledSourceDirectories(force);
            } else if (force) {
                ScanRoot configured;
                configured.path = root;
                core.scanService()->scanSourceRoots({configured}, true);
            } else {
                core.scanService()->startScan(root);
            }
            if (!priority.empty()) core.scanService()->ensureDirectoryScanned(priority);
            if (cancel) core.scanService()->cancel();
        });
        const bool finished = nt::waitFor([&] {
            return std::ranges::any_of(outcomes, [](const auto &result) { return !result.background; });
        }, 10000);
        require(finished, "Ordinary scan post never emitted a foreground receipt. Last notice: " + notice);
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

Captured capture(const d::CorePath &corePath, const std::string &root, std::string_view name)
{
    auto reader = take(d::CoreStore::open(corePath));
    const auto token = take(reader.fileRoot(root));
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

void captureRetry(d::DomainCoordinator &owner, const d::CorePath &path, const std::string &root,
    const std::string &target, const Captured &first)
{
    const auto scan = take(submit<d::CoreCommandOutcome>(owner, d::CoreCommand{
        "read-guard-root", d::BeginFileScan{root}, {}}));
    const auto relative = fileNameOf(target);
    const auto trigger = take(submit<d::CoreCommandOutcome>(owner, d::CoreCommand{"read-guard-mark",
        d::UpdateFilePlacements{*scan.fileScan, {{relative, first.placement.handle.version, first.placement.signature, true}}}, {}}));
    auto track = std::make_shared<Track>();
    MetadataBlob::FullMetadata full;
    auto witness = TagReader{}.readObserved(target, first.placement.signature, *track, full);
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
        "read-guard-new-epoch", d::BeginFileScan{root}, {}}));
    const auto requeued = take(submit<d::CoreCommandOutcome>(owner, d::CoreCommand{"read-guard-requeue",
        d::UpdateFilePlacements{*later.fileScan, {{relative, admitted.fileCapture->handle.version,
            witness->signature, true}}}, {}}));
    const auto replacement = joinPath(root, "substitute.flac"s);
    require(copyFile(target, replacement), "Could not create private substitute audio");
    stamp(replacement, *witness->signature.mtimeNanoseconds);
    const auto saved = joinPath(root, "saved.flac"s);
    require(renamePath(target, saved) && renamePath(replacement, target), "Could not substitute fixture audio");
    const d::FileCaptureTarget selectedAgain{*later.fileScan, relative, requeued.filePlacements.front(), witness->signature};
    const auto substitute = submit<d::CoreCommandOutcome>(owner, d::CoreCommand{
        "read-guard-replaced", d::CompleteFileCapture{selectedAgain, *witness,
            muzaiten::scanner::fileTagCaptureFromTrack(*track)}, {}});
    require(!substitute && substitute.error().code == d::CoreErrorCode::StaleRevision,
        "An equal-signature replacement authorized an earlier buffer");
    require(removeFile(target) && renamePath(saved, target), "Could not restore fixture audio");
    const auto replay = take(submit<d::CoreCommandOutcome>(owner, original));
    require(replay.replayed && replay.fileCapture->handle == admitted.fileCapture->handle,
        "Replay after a newer placement did not return the original version");
}

d::CoreCommand lostCaptureCommand(const d::CorePath &path, const std::string &mediaPath)
{
    const auto reader = take(d::CoreStore::open(path));
    auto pending = take(reader.pendingFileRead(mediaPath));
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
    auto command = lostCaptureCommand(path.corePath(), std::string(nativePath));
    dropCaptureAck = true;
    take(submit<d::CoreCommandOutcome>(*writer, std::move(command)));
    throw std::runtime_error("Capture unexpectedly acknowledged after injected process loss");
}

void replayAfterProcessLoss(muzaiten::test::ProcessCoordinator &owner, const d::HistoryPath &path,
    const d::GenerationId &generation, const std::string &mediaPath)
{
    const auto original = lostCaptureCommand(path.corePath(), mediaPath);
    const auto &attempt = std::get<d::CompleteFileCapture>(original.body);
    owner.reset();

    const auto process = nt::runProcess(selfExePath(),
        {"--drop-capture-ack", generation.text(), mediaPath}, 20000);
    require(!process.timedOut && process.error.empty() && process.termSignal != 0
        && process.stdoutData.contains("Capture committed before acknowledgement"),
        "Fixture process did not die at committed capture");
    owner = open(path, d::DomainOpen::ExistingPair);
    const auto reopened = take(take(d::CoreStore::open(path.corePath())).currentFileCapture(attempt.target.handle.file));
    require(reopened && reopened->version == attempt.target.handle.version + 1,
        "Committed unacknowledged file capture did not survive restart");
    const auto next = take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{
        "new-epoch-after-capture-loss", d::BeginFileScan{parentDir(mediaPath)}, {}}));
    retag(mediaPath, "Newest", "1", afterCode, false);
    stamp(mediaPath, 908000000);
    const auto newWitness = scanPathWitness(mediaPath);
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

void qualifiesSharing(const d::CorePath &path, const Captured &captured, const std::string &scratch,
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
    const auto output = getEnvVar("MZT_TEST_SCAN_TWIN_DIR", dirPath(scratch));
    const auto privatePath = std::filesystem::path(output) / (std::string(label) + "-private.mzt");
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
            require(data.find(captured.placement.handle.file) == data.npos && data.find(dirPath(scratch)) == data.npos
                && data.find("private-metadata/1") == data.npos && data.find("org.muzaiten.file-tags") == data.npos
                && data.find(captured.capture.recording) != data.npos, "Ordinary sharing leaked local scan facts");
        }
    }
}

void retagCredits(const std::string &path, const char *position, std::initializer_list<const char *> names,
    const char *display, long fraction, const std::string &artistCode = {})
{
    retag(path, "Credits", position, beforeCode);
    TagLib::FileRef file(path.c_str(), false);
    auto props = file.file()->properties();
    TagLib::StringList artists;
    for (const auto *name : names) artists.append(name);
    props.replace("ARTISTS", artists);
    props.replace("ARTIST", TagLib::StringList{display});
    if (!artistCode.empty()) props.replace("MUSICBRAINZ_ARTISTID", TagLib::StringList{artistCode.c_str()});
    require(file.file()->setProperties(props).isEmpty() && file.file()->save(), "Could not write synthetic credits");
    stamp(path, fraction);
}

d::LinkKey slotKey(const Captured &file)
{
    return {file.placement.handle.file, "file-of", d::EntityTarget{*file.capture.track}};
}

int scanFileRatings(const std::string &directory)
{
    nt::TempDir scratch;
    require(scratch.isValid() && setEnvVar("MUZAITEN_STATE_ROOT", joinPath(scratch, "ratings"s)),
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
    const auto token = take(reader.fileRoot(directory));
    require(token.has_value(), "Missing rating fixture root");
    const auto placements = take(reader.filePlacements(token->root, "", d::maxFilePlacementPage));
    auto rows = muzaiten::native::Json::object();
    for (const auto &file : placements) {
        const auto capture = take(reader.currentFileCapture(file.handle.file));
        require(capture && capture->version == file.handle.version && capture->signature == file.signature,
            "A rating fixture has no current committed capture after restart");
        const auto rating = capture->ratingObservation();
        require(rating.has_value(), "A verified rating capture cannot be decoded");
        const auto selected = take(reader.groupedAnnotations(install.listener, capture->recording, "rating/1"));
        require(selected.heads.empty(), "Reading a file emitted a user rating");

        const auto raw = [](const std::optional<std::vector<std::string>> &list) -> muzaiten::native::Json {
            if (!list) return nullptr;
            auto arr = muzaiten::native::Json::array();
            for (const auto &item : *list) arr.push_back(item);
            return arr;
        };
        rows[file.relativePath] = {
            {"exact", rating->value ? muzaiten::native::Json(*rating->value) : muzaiten::native::Json(nullptr)},
            {"rating", raw(rating->fields.rating)}, {"fmps", raw(rating->fields.fmps)},
        };
    }
    std::cout << rows.dump() << '\n';
    return 0;
}

d::CoreCommand ratingCommand(const d::CorePath &core, const std::string &file, std::string command,
    std::optional<unsigned> value)
{
    auto selected = take(take(d::CoreStore::open(core)).ratingSelection(file));
    require(selected.has_value(), "Real scan did not provide an accepted rating selection");
    return {std::move(command), d::EditLocalRating{std::move(*selected), 123, {value}}, {}};
}

int crashRating(char **argv)
{
    const auto profile = StoreGeneration::select();
    const auto path = take(d::HistoryPath::checked(profile.profile(), take(d::GenerationId::parse(argv[2]))));
    auto command = ratingCommand(path.corePath(), std::string(argv[3]), argv[4], 87);
    auto owner = open(path, d::DomainOpen::ExistingPair);
    crashRatingBeforeCommit = std::string_view(argv[5]) == "before";
    dropRatingAck = !crashRatingBeforeCommit;
    take(submit<d::CoreCommandOutcome>(*owner, std::move(command)));
    throw std::runtime_error("Rating unexpectedly acknowledged across process loss");
}

std::string fileContents(const std::string &path)
{
    const auto data = nt::readFile(path);
    require(data.has_value(), "Unable to read synthetic media");
    return *data;
}

std::vector<std::vector<std::optional<std::string>>> coreSql(const StoreGeneration &profile,
    const d::GenerationId &generation, const char *sql, std::initializer_list<std::string_view> binds = {})
{
    const auto dbPath = joinPath(std::string(profile.profile().data), 
        "generations/"s + std::string(generation.text()) + "/core.sqlite"s);
    sqlite3 *raw = nullptr;
    require(sqlite3_open_v2((dbPath).c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK,
        "Cannot open Core SQLite for test inspection");
    const auto closeDb = nt::makeScopeGuard([&] { sqlite3_close(raw); });
    sqlite3_stmt *stmt = nullptr;
    require(sqlite3_prepare_v2(raw, sql, -1, &stmt, nullptr) == SQLITE_OK, sqlite3_errmsg(raw));
    const auto finalize = nt::makeScopeGuard([&] { sqlite3_finalize(stmt); });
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
    require(nt::waitFor([&] {
        const auto idle = await<Async::Result<bool>>([&](auto reply) {
            runtime.caller.queryValue(runtime.caller.aliveToken(), [](AppCore &core) {
                return !core.ratingSyncService()->running();
            }, std::move(reply));
        });
        return idle.ok() && *idle.value;
    }, 15000), "Rating worker did not become idle");
}

std::pair<std::string, d::RatingIntentState> rateThroughRuntime(ScanRuntime &runtime, const d::CorePath &core,
    const std::string &file, int score)
{
    std::optional<RatingEditAck> ack;
    runtime.caller.post([&runtime, &ack, file, score](AppCore &app) {
        auto *ratings = app.ratingSyncService();
        const auto done = [&runtime, &ack](RatingEditAck reply) {
            muzaiten::native::postGuarded(*runtime.loop, runtime.caller.aliveToken(), [&ack, reply = std::move(reply)]() mutable {
                ack = std::move(reply);
            });
        };
        ratings->selectTrackForRating(file, [ratings, score, done](Track selected, std::string error) {
            if (!error.empty()) return done({std::move(error), {}, {}, {}, -1});
            ratings->applyIsolatedRating(selected, score, done);
        });
    });
    require(nt::waitFor([&] { return ack.has_value(); }, 10000), "Timed out waiting for rating acknowledgement");
    require(ack->error.empty() && !ack->edit.empty(), "Rating failed: " + ack->error);
    const auto edit = ack->edit;
    const auto selectedFile = ack->file;
    std::optional<d::RatingIntentState> settledState;
    require(nt::waitFor([&] {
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

std::string digest(const std::string &path);

void qualifyPublicationRecoveryAndRollback(const std::string &scratch)
{
    namespace scanner = muzaiten::scanner;
    using State = d::RatingIntentState;
    using Action = d::ChangeRatingIntent::Action;
    using PubState = scanner::RatingFilePublication::State;

    const auto restoreRoot = nt::ScopedEnv::preserve("MUZAITEN_STATE_ROOT");
    const auto area = joinPath(scratch, "publication-recovery"s);
    require(mkpath(area + "/profile"s) && mkpath(area + "/media"s)
        && mkpath(area + "/stages"s), "Missing recovery fixture directories");
    const auto stageRoot = area + "/stages"s;
    require(chmod((stageRoot).c_str(), 0700) == 0, "Could not secure recovery stage root");
    require(setEnvVar("MUZAITEN_STATE_ROOT", (area + "/profile"s)), "Could not isolate recovery profile");

    const auto profile = StoreGeneration::select();
    const auto generation = d::GenerationId::mint();
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    const auto &core = path.corePath();
    auto owner = open(path, d::DomainOpen::InitializePair);
    owner.reset();

    const std::string mediaDir(area + "/media"s);
    const auto makeFixture = [&](const std::string &name, const char *title) {
        const auto p = media(mediaDir, name);
        retag(p, title, "1", {});
        return p;
    };
    const auto setRatingTags = [&](const std::string &filePath, const char *ratingText, const char *fmpsText) {
        TagLib::FileRef file((filePath).c_str(), false);
        require(!file.isNull(), "Could not open recovery fixture for rating tags");
        auto props = file.file()->properties();
        props.replace("RATING", {TagLib::String(ratingText)});
        props.replace("FMPS_RATING", {TagLib::String(fmpsText)});
        require(file.file()->setProperties(props).isEmpty() && file.file()->save(),
            "Could not save recovery fixture rating tags");
    };
    const auto rollbackDirect = makeFixture("rollback-direct.flac"s, "Rollback Direct");
    const auto rollbackWorker = makeFixture("rollback-worker.flac"s, "Rollback Worker");
    const auto rollbackCrashAfterAck = makeFixture("rollback-crash-after-ack.flac"s, "Rollback Crash After Ack");
    const auto rollbackCrashAfterCleanup = makeFixture("rollback-crash-after-cleanup.flac"s, "Rollback Crash After Cleanup");
    const auto cleanupGateFile = makeFixture("cleanup-gate.flac"s, "Cleanup Gate");
    const auto cancelEdit = makeFixture("cancel-external.flac"s, "Cancel External");
    const auto supersedeEdit = makeFixture("supersede-external.flac"s, "Supersede External");
    const auto matchingCancel = makeFixture("matching-cancel.flac"s, "Matching Cancel");
    const auto matchingSupersede = makeFixture("matching-supersede.flac"s, "Matching Supersede");
    const auto matchingRace = makeFixture("matching-race.flac"s, "Matching Race");
    const auto coreConflict = makeFixture("core-conflict.flac"s, "Core Conflict");
    const auto displacedVacant = makeFixture("displaced-vacant.flac"s, "Displaced Vacant");
    const auto displacedOccupied = makeFixture("displaced-occupied.flac"s, "Displaced Occupied");
    const auto publishedConflict = makeFixture("published-conflict.flac"s, "Published Conflict");
    const auto fsyncUntouched = makeFixture("fsync-untouched.flac"s, "Fsync Untouched");
    const auto fsyncUntouchedCtime = makeFixture("fsync-untouched-ctime.flac"s, "Fsync Untouched Ctime");
    const auto fsyncPublished = makeFixture("fsync-published.flac"s, "Fsync Published");
    const auto fsyncRollback = makeFixture("fsync-rollback.flac"s, "Fsync Rollback");
    setRatingTags(matchingCancel, "85", "0.85");
    setRatingTags(matchingSupersede, "85", "0.85");
    setRatingTags(matchingRace, "85", "0.85");

    const auto noopMovedRoot = area + "/noop-moved"s;
    require(mkpath(noopMovedRoot), "Missing moved-parent noop fixture directory");
    const auto noopCancelMoved = media(dirPath(noopMovedRoot), "noop-cancel-moved.flac"s);
    const auto noopSupersedeMoved = media(dirPath(noopMovedRoot), "noop-supersede-moved.flac"s);
    retag(noopCancelMoved, "Noop Cancel Moved", "1", {});
    retag(noopSupersedeMoved, "Noop Supersede Moved", "1", {});
    setRatingTags(noopCancelMoved, "85", "0.85");
    setRatingTags(noopSupersedeMoved, "85", "0.85");

    const auto reorgRootPath = area + "/reorg-root"s;
    const auto reorgAlbumPath = reorgRootPath + "/album"s;
    require(mkpath(reorgAlbumPath), "Missing reorg fixture directory");
    const auto reorgFile = media(dirPath(reorgAlbumPath), "reorg.flac"s);
    retag(reorgFile, "Root Reorg Track", "1", {});

    {
        ScanRuntime runtime(profile, generation);
        runtime.scan(dirPath(mediaDir));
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
    const auto stageJournal = [&](d::DomainCoordinator &writer, const std::string &file, unsigned score) -> PreparedIntent {
        const auto editId = id("edit");
        const auto cmd = ratingCommand(core, file, editId, score);
        const auto outcome = take(submit<d::CoreCommandOutcome>(writer, cmd));
        require(outcome.ratingTargets.size() == 1 && outcome.ratingTargets.front().state == State::Pending,
            "Recovery fixture intent was not pending");
        const auto intentId = outcome.ratingTargets.front().id;
        const auto attemptId = id("edit");
        take(submit<d::CoreCommandOutcome>(writer, d::CoreCommand{attemptId,
            d::ChangeRatingIntent{Action::Claim, intentId, {}}, {}}));
        auto stage = scanner::prepareCoreRatingMirror(core, intentId, attemptId, stageRoot);
        require(stage.has_value(), "Could not prepare recovery mirror stage");
        auto pub = scanner::RatingFilePublication::prepare(*stage);
        require(pub.has_value(), "Could not prepare recovery publication");
        take(await<d::CoreResult<void>>([&](auto reply) {
            take(writer.recordRatingJournal(writer.aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
        }));
        return {intentId, editId, attemptId, std::move(*stage), std::move(*pub)};
    };
    const auto sideDirs = [&] {
        return listRatingEditDirs(mediaDir);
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
        const auto before = *scanPathWitness(rollbackDirect);
        const auto origBytes = fileContents(rollbackDirect);
        const auto backupPath = item.publication.originalBackupPath();
        nt::wait(20);
        require(std::rename((rollbackDirect).c_str(), backupPath.c_str()) == 0
            && std::rename(backupPath.c_str(), (rollbackDirect).c_str()) == 0,
            "Could not simulate directory-rename rollback");
        const auto afterRollback = scanPathWitness(rollbackDirect);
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
            && sideDirs().empty() && fileContents(rollbackDirect) == origBytes,
            "Rollback cleanup failed to clear journal or side directory");
    }

    // 2. Rollback recovered through CoreRatingWorker does not become ExternalConflict or orphan output.
    {
        auto item = stageJournal(*owner, rollbackWorker, 87);
        const auto backupPath = item.publication.originalBackupPath();
        const auto origBytes = fileContents(rollbackWorker);
        nt::wait(20);
        require(std::rename((rollbackWorker).c_str(), backupPath.c_str()) == 0
            && std::rename(backupPath.c_str(), (rollbackWorker).c_str()) == 0,
            "Could not simulate worker rollback");
        const auto intentId = item.intent;
        owner.reset();
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            require(nt::waitFor([&] { return intentRow(intentId).first != State::Pending; }, 10000),
                "Worker did not settle rolled-back intent");
            waitRatingIdle(runtime);
            runtime.stop();
        }
        require(intentRow(intentId) == std::pair{State::Stale, std::optional<int>{}}
            && sideDirs().empty() && fileContents(rollbackWorker) == origBytes,
            "Worker recovery misclassified rolled-back file or orphaned staging output");
        owner = open(path, d::DomainOpen::ExistingPair);
    }

    // 2b. Interruption immediately after rollback settlement (before cleanup) and after cleanup (before cleanup ack).
    for (const bool preCleaned : {false, true}) {
        const auto &target = preCleaned ? rollbackCrashAfterCleanup : rollbackCrashAfterAck;
        auto item = stageJournal(*owner, target, 87);
        const auto backupPath = item.publication.originalBackupPath();
        const auto origBytes = fileContents(target);
        nt::wait(20);
        require(std::rename((target).c_str(), backupPath.c_str()) == 0
            && std::rename(backupPath.c_str(), (target).c_str()) == 0,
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
            require(item.publication.cleanup(PubState::Unchanged) && sideDirs().empty(),
                "Pre-cleanup did not remove side directory");
        } else {
            require(!sideDirs().empty(), "Expected staged side/output to remain before crash recovery");
        }
        require(intentRow(item.intent) == std::pair{State::Stale, std::optional<int>{1}},
            "Cleanup obligation journal row missing before restart");
        const auto intentId = item.intent;
        owner.reset();
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            require(nt::waitFor([&] { return intentRow(intentId) == std::pair{State::Stale, std::optional<int>{}}; }, 10000),
                "Restart recovery did not complete rollback cleanup obligation");
            waitRatingIdle(runtime);
            require(std::ranges::all_of(runtime.notices, [](const std::string &msg) {
                return msg == "Library metadata complete"s;
            }), "Rollback cleanup recovery emitted unexpected notices: " + joinStrings(runtime.notices, " | "));
            runtime.stop();
        }
        require(sideDirs().empty() && fileContents(target) == origBytes,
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
        const auto version = take(take(d::CoreStore::open(core)).ratingSelection(cleanupGateFile))->version;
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
        require(retryClaim.has_value() && sideDirs().empty() && fileContents(cleanupGateFile) == initialBytes,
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
        const auto external = media(dirPath(area), supersede ? "ext-sup.flac"s : "ext-can.flac"s);
        retag(external, "External Edit After Fence", "1", {});
        const auto extDigest = digest(external);
        require(std::rename((external).c_str(), (target).c_str()) == 0,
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
            && sideDirs().empty() && digest(target) == extDigest,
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
            require(nt::waitFor([&] { return intentRow(intentId) == std::pair{expectedState, std::optional<int>{}}; }, 10000),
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
        const auto movedAway = noopMovedRoot + "-away"s;
        require(renamePath(noopMovedRoot, movedAway), "Could not move parent directory away for no-op test");
        const auto cancelId = cancelItem.intent;
        const auto supersedeId = supersedeItem.intent;
        owner.reset();
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            require(nt::waitFor([&] {
                return intentRow(cancelId) == std::pair{State::Cancelled, std::optional<int>{}}
                    && intentRow(supersedeId) == std::pair{State::Superseded, std::optional<int>{}};
            }, 10000), "Moved-parent restart recovery overwrote Cancelled/Superseded no-op intents");
            waitRatingIdle(runtime);
            runtime.stop();
        }
        require(fileContents(movedAway + "/noop-cancel-moved.flac"s) == cancelBytes
            && fileContents(movedAway + "/noop-supersede-moved.flac"s) == supersedeBytes,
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
        const auto replacement = media(dirPath(area), "matching-replaced-33.flac"s);
        retag(replacement, "Matching Race", "1", {});
        setRatingTags(replacement, "33", "0.33");
        const auto replacedDigest = digest(replacement);
        require(std::rename((replacement).c_str(), (matchingRace).c_str()) == 0,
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
            require(std::ranges::all_of(runtime.notices, [](const std::string &msg) {
                return msg == "Library metadata complete"s;
            }) && intentRow(intentId) == std::pair{State::ExternalConflict, std::optional<int>{1}},
                "Restart after Matching->ExternalConflict downgrade behaved unexpectedly: "
                + joinStrings(runtime.notices, " | "));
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
        const auto content = d::binding::FileContentProof::readVerified(dirPath(mediaDir),
            "core-conflict.flac", *observed, track, rawToHex(item.publication.outputDigest()));
        require(content != nullptr, "Could not compute content proof for core-conflict fixture");
        auto read = std::make_shared<d::RatingPublicationRead>(d::RatingPublicationRead{*observed,
            muzaiten::scanner::fileTagCaptureFromTrack(track), content});

        const auto external = media(dirPath(area), "ext-core-conflict.flac"s);
        retag(external, "External Core Replacement", "1", {});
        const auto extDigest = digest(external);
        require(std::rename((external).c_str(), (coreConflict).c_str()) == 0,
            "Could not replace published file before Core settlement");

        const auto settled = take(await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
            take(owner->settleRatingPublication(owner->aliveToken(), item.intent, item.attempt, State::Published, true, read,
                std::move(reply), true));
        }));
        require(settled.disposition == State::ExternalConflict && settled.preservedOriginal == backupPath && !settled.cleanupNeeded,
            "Core-detected replacement did not return ExternalConflict with preserved original path");
        require(intentRow(item.intent) == std::pair{State::ExternalConflict, std::optional<int>{1}}
            && digest(coreConflict) == extDigest && digest(backupPath) == origDigest,
            "Core-detected replacement lost external occupant or preserved original");
        {
            const auto reviewRows = take(take(d::CoreStore::open(core)).ratingReview({}));
            const auto rowIt = std::ranges::find(reviewRows, item.intent, [](const auto &r) { return r.target.id; });
            require(rowIt != reviewRows.end() && rowIt->target.state == State::ExternalConflict
                && rowIt->preservedOriginal == backupPath,
                "ratingReview did not expose preserved original path for Core-detected conflict");
        }
        owner.reset();
        std::vector<std::string> restartNotices;
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            waitRatingIdle(runtime);
            restartNotices = runtime.notices;
            runtime.stop();
        }
        const auto expectedPath = backupPath;
        require(std::ranges::any_of(restartNotices, [&](const std::string &msg) {
            return msg.contains(expectedPath) && !msg.contains(std::string_view("\xe2\x80\x94"));
        }), "Restart recovery did not disclose preserved original path for Core-detected conflict: "
            + joinStrings(restartNotices, " | "));
        require(digest(backupPath) == origDigest,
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
                require(std::ranges::none_of(runtime.notices, [&](const std::string &msg) {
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
        for (const auto &side : sideDirs()) removeRecursively(joinPath(mediaDir, side));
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
        require(lstat((reorgRootPath).c_str(), &oldRootStat) == 0
            && lstat((reorgAlbumPath).c_str(), &oldAlbumStat) == 0,
            "Missing initial reorg root stat");
        Track track;
        MetadataBlob::FullMetadata meta;
        const auto observed = TagReader().readObserved(item.publication.path(), item.publication.preparedFile().signature, track, meta);
        require(observed && observed == verified, "Could not read tags for reorg fixture");
        const auto encoded = MetadataBlob::encode(meta);
        track.fullMetadataBlob = encoded.data;
        track.fullMetadataRawSize = encoded.rawSize;
        const auto staleContent = d::binding::FileContentProof::readVerified(reorgRootPath,
            "album/reorg.flac", *observed, track, rawToHex(item.publication.outputDigest()));
        require(staleContent != nullptr && staleContent->root().inode == oldRootStat.st_ino,
            "Could not build pre-reorg content proof");
        auto staleRead = std::make_shared<d::RatingPublicationRead>(
            d::RatingPublicationRead{*observed, muzaiten::scanner::fileTagCaptureFromTrack(track), staleContent});
        const auto publishedHex = digest(reorgFile);

        const auto movedOldRoot = area + "/reorg-root-old"s;
        require(renamePath(reorgRootPath, movedOldRoot)
            && mkdirOne(reorgRootPath)
            && renamePath(movedOldRoot + "/album"s, reorgAlbumPath),
            "Could not reorganize library root while retaining album and file inodes");
        struct stat newRootStat {}, newAlbumStat {};
        require(lstat((reorgRootPath).c_str(), &newRootStat) == 0
            && lstat((reorgAlbumPath).c_str(), &newAlbumStat) == 0
            && newRootStat.st_ino != oldRootStat.st_ino
            && newAlbumStat.st_ino == oldAlbumStat.st_ino
            && scanPathWitness(reorgFile) == observed,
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
            require(nt::waitFor([&] { return intentRow(intentId) == std::pair{State::Published, std::optional<int>{1}}; }, 10000),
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
            {reorgRootPath});
        require(proofRows.size() == 1 && proofRows[0][0] == publishedHex
            && proofRows[0][1] == std::to_string(newRootStat.st_dev)
            && proofRows[0][2] == std::to_string(newRootStat.st_ino),
            "Recovery committed the stale scan-root inode instead of the replacement root inode");
        require(listRatingEditDirs(reorgAlbumPath).empty(),
            "Reorg recovery did not retire staging directory");
        // Verify FileContentProof rejects symlinked scan roots and stale root identities.
        {
            const auto currentWitness = scanPathWitness(reorgFile).value();
            Track verifyTrack;
            MetadataBlob::FullMetadata verifyMeta;
            require(TagReader().readObserved(reorgFile, currentWitness.signature, verifyTrack, verifyMeta)
                == currentWitness, "Could not read reorg file for root verification check");
            const auto linkRoot = area + "/reorg-root-symlink"s;
            require(symlink((reorgRootPath).c_str(), (linkRoot).c_str()) == 0,
                "Could not create symlinked root fixture");
            require(!d::binding::FileContentProof::readVerified(linkRoot, "album/reorg.flac",
                currentWitness, verifyTrack, publishedHex),
                "FileContentProof::readVerified accepted a symlinked scan root");
            const auto validProof = d::binding::FileContentProof::readVerified(reorgRootPath,
                "album/reorg.flac", currentWitness, verifyTrack, publishedHex);
            require(validProof && validProof->verifyLocation(reorgRootPath, "album/reorg.flac")
                && !validProof->verifyLocation(linkRoot, "album/reorg.flac"),
                "FileContentProof::verifyLocation did not distinguish real and symlinked roots");
            require(unlink((linkRoot).c_str()) == 0, "Could not clean up symlinked root");
        }
        owner = open(path, d::DomainOpen::ExistingPair);
    }

    // 4. Crash after external atomic replacement was moved to side/original restores E to vacant library path.
    {
        auto item = stageJournal(*owner, displacedVacant, 87);
        const auto backupPath = item.publication.originalBackupPath();
        const auto external = media(dirPath(area), "ext-displaced.flac"s);
        retag(external, "User Displaced Replacement", "1", {});
        struct stat extStat {};
        require(lstat((external).c_str(), &extStat) == 0, "Missing displaced external fixture");
        const auto extDigest = digest(external);
        require(unlink((displacedVacant).c_str()) == 0
            && std::rename((external).c_str(), backupPath.c_str()) == 0,
            "Could not simulate crash with displaced replacement in side/original");
        const auto intentId = item.intent;
        owner.reset();
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            require(nt::waitFor([&] { return intentRow(intentId).first == State::ExternalConflict; }, 10000),
                "Worker did not settle displaced-replacement recovery");
            waitRatingIdle(runtime);
            runtime.stop();
        }
        struct stat restoredStat {};
        require(lstat((displacedVacant).c_str(), &restoredStat) == 0
            && restoredStat.st_ino == extStat.st_ino && digest(displacedVacant) == extDigest
            && sideDirs().empty(),
            "Recovery left displaced external replacement stranded or orphaned staging files");
        owner = open(path, d::DomainOpen::ExistingPair);
    }

    // 5. Crash with E in side/original while library path is already re-occupied preserves both and surfaces staging path.
    {
        auto item = stageJournal(*owner, displacedOccupied, 87);
        const auto backupPath = item.publication.originalBackupPath();
        const auto externalFirst = media(dirPath(area), "ext-first.flac"s);
        retag(externalFirst, "First Displaced User File", "1", {});
        const auto externalSecond = media(dirPath(area), "ext-second.flac"s);
        retag(externalSecond, "Second Occupying User File", "1", {});
        struct stat firstStat {}, secondStat {};
        require(lstat((externalFirst).c_str(), &firstStat) == 0
            && lstat((externalSecond).c_str(), &secondStat) == 0, "Missing re-occupied fixtures");
        const auto firstDigest = digest(externalFirst);
        const auto secondDigest = digest(externalSecond);
        require(std::rename((externalFirst).c_str(), backupPath.c_str()) == 0
            && std::rename((externalSecond).c_str(),
                (displacedOccupied).c_str()) == 0,
            "Could not simulate re-occupied target path with displaced original");
        const auto intentId = item.intent;
        owner.reset();
        std::vector<std::string> capturedNotices;
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            require(nt::waitFor([&] { return intentRow(intentId) == std::pair{State::ExternalConflict, std::optional<int>{1}}; }, 10000),
                "Worker did not settle re-occupied displacement conflict");
            waitRatingIdle(runtime);
            capturedNotices = runtime.notices;
            runtime.stop();
        }
        struct stat liveStat {}, keptStat {};
        require(lstat((displacedOccupied).c_str(), &liveStat) == 0
            && liveStat.st_ino == secondStat.st_ino && digest(displacedOccupied) == secondDigest
            && lstat(backupPath.c_str(), &keptStat) == 0 && keptStat.st_ino == firstStat.st_ino
            && digest(backupPath) == firstDigest,
            "Re-occupied recovery overwrote the live occupant or lost the preserved displaced file");
        const auto expectedPath = backupPath;
        require(std::ranges::any_of(capturedNotices, [&](const std::string &msg) {
            return msg.contains(expectedPath) && !msg.contains(std::string_view("\xe2\x80\x94"));
        }), "Recovery notice did not surface the exact preserved staging path: "
            + joinStrings(capturedNotices, " | "));
        // Clean up the preserved side directory so the final negative control starts clean.
        require(unlink(backupPath.c_str()) == 0, "Could not remove preserved original fixture");
        for (const auto &side : sideDirs()) {
            removeRecursively(joinPath(mediaDir, side));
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
            && digest(backupPath) == origDigest,
            "Post-publish conflict failed to record ExternalConflict or deleted preserved original");
        require(unlink(backupPath.c_str()) == 0, "Could not clean up conflict negative control backup");
        for (const auto &side : sideDirs()) {
            removeRecursively(joinPath(mediaDir, side));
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
        const auto guardFault = nt::makeScopeGuard(clearFsyncFault);
        const std::string mediaNative = (dirPath(mediaDir));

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
                require(std::ranges::contains(runtime.notices, "Could not sync rating directory; deferring rating settlement"s)
                    && !std::ranges::contains(runtime.notices, "Rating scan root is currently unavailable"s),
                    "Directory fsync failure reported unavailable scan root instead of durability error");
                runtime.stop();
                clearFsyncFault();
                require(intentRow(intentId) == std::pair{State::Pending, std::optional<int>{0}}
                    && pathExists(outputFile)
                    && fileContents(fsyncUntouched) == origBytes,
                    "Exact untouched fsync failure settled ExternalConflict or deleted staged output");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(nt::waitFor([&] {
                    return intentRow(intentId) == std::pair{State::Published, std::optional<int>{1}};
                }, 10000), "Exact untouched layout did not recover to Published after fsync fault cleared");
                waitRatingIdle(runtime);
                runtime.stop();
            }
            require(sideDirs().empty(), "Exact untouched recovery left staging behind");
            owner = open(path, d::DomainOpen::ExistingPair);
        }

        // 7a-ctime. Source untouched in content/attributes with advanced ctime and output staged.
        {
            auto item = stageJournal(*owner, fsyncUntouchedCtime, 87);
            const auto sideDir = sidePathFor(item.publication);
            const auto outputFile = sideDir + "/output";
            const auto backupPath = item.publication.originalBackupPath();
            const auto origBytes = fileContents(fsyncUntouchedCtime);
            nt::wait(20);
            require(std::rename((fsyncUntouchedCtime).c_str(), backupPath.c_str()) == 0
                && std::rename(backupPath.c_str(), (fsyncUntouchedCtime).c_str()) == 0,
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
                    && pathExists(outputFile)
                    && fileContents(fsyncUntouchedCtime) == origBytes,
                    "Advanced-ctime untouched fsync failure settled ExternalConflict or deleted staged output");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(nt::waitFor([&] {
                    return intentRow(intentId) == std::pair{State::Stale, std::optional<int>{}};
                }, 10000), "Advanced-ctime untouched layout did not settle cleanly after fsync fault cleared");
                waitRatingIdle(runtime);
                runtime.stop();
            }
            require(sideDirs().empty() && fileContents(fsyncUntouchedCtime) == origBytes,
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
            const auto pubWitness = *scanPathWitness(fsyncPublished);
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
                    && pathExists(backupPath)
                    && digest(fsyncPublished) == pubDigest,
                    "Published fsync failure settled ExternalConflict or altered files");
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(nt::waitFor([&] {
                    return intentRow(intentId) == std::pair{State::Published, std::optional<int>{1}};
                }, 10000), "Published layout did not recover after fsync fault cleared");
                waitRatingIdle(runtime);
                runtime.stop();
            }
            require(scanPathWitness(fsyncPublished) == pubWitness
                && digest(fsyncPublished) == pubDigest && sideDirs().empty(),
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
            const auto before = *scanPathWitness(fsyncRollback);
            require(std::rename((fsyncRollback).c_str(), backupPath.c_str()) == 0,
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
            const auto afterRestore = scanPathWitness(fsyncRollback);
            require(afterRestore && afterRestore->device == before.device && afterRestore->inode == before.inode
                && fileContents(fsyncRollback) == origBytes
                && !pathExists(backupPath)
                && pathExists(outputFile)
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
                require(nt::waitFor([&] {
                    return intentRow(intentId) == std::pair{State::Stale, std::optional<int>{}};
                }, 10000), "Rollback layout did not settle cleanly after fsync fault cleared");
                waitRatingIdle(runtime);
                runtime.stop();
            }
            require(sideDirs().empty() && fileContents(fsyncRollback) == origBytes,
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
    nt::TempDir scratch;
    require(scratch.isValid() && setEnvVar("MUZAITEN_STATE_ROOT", joinPath(scratch, "profile"s)),
        "Missing private rating profile");
    const auto profile = StoreGeneration::select();
    const auto generation = d::GenerationId::mint();
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    const auto &core = path.corePath();
    auto owner = open(path, d::DomainOpen::InitializePair);
    owner.reset();

    std::string directory(dirPath(scratch));
    require(mkdirOne(joinPath(directory, "media"s)) && mkdirOne(joinPath(directory, "stages"s)), "Missing private rating fixtures");
    const std::string root(joinPath(scratch, "media"s));
    const auto stageRoot = joinPath(scratch, "stages"s);
    require(chmod((stageRoot).c_str(), 0700) == 0, "Missing private rating stage root");
    const auto first = media(root, "first.flac"s, 440);
    const auto second = media(root, "second.flac"s, 480);
    const auto third = media(root, "edition.flac"s, 520);
    const auto fourth = media(root, "split-alias.flac"s, 560);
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
        runtime.scan(dirPath(root));
        runtime.stop();
    }
    const auto a = capture(core, dirPath(root), "first.flac");
    const auto b = capture(core, dirPath(root), "second.flac");
    const auto edition = capture(core, dirPath(root), "edition.flac");
    const auto splitTarget = capture(core, dirPath(root), "split-alias.flac");
    require(a.edition != edition.edition && a.capture.recording != edition.capture.recording
        && splitTarget.capture.recording != a.capture.recording
        && splitTarget.capture.recording != b.capture.recording
        && splitTarget.capture.recording != edition.capture.recording
        && a.capture.witness == scanPathWitness(first), "Rating fixtures lack independent edition or native evidence");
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

    const auto kill = [&](std::string phase, std::string marker) {
        const auto child = nt::runProcess(selfExePath(), {"--crash-rating", generation.text(),
            first, set.id, phase}, 20000);
        require(!child.timedOut && child.error.empty() && child.termSignal != 0
            && child.stdoutData.contains(marker), "Rating fixture did not crash at the expected boundary");
    };
    owner.reset();
    kill("before"s, "Rating intents inserted before commit");
    require(prior(selection.recording).heads.empty()
        && take(take(d::CoreStore::open(core)).ratingIntents(set.id)).empty(),
        "Process loss before commit leaked rating or intent rows");
    kill("after"s, "Rating intents committed before acknowledgement");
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
        const auto originalRoot = getEnvVar("MUZAITEN_STATE_ROOT");
        const auto clone = joinPath(scratch, "clone"s);
        require(setEnvVar("MUZAITEN_STATE_ROOT", clone), "Could not isolate a cloned profile");
        const auto foreign = StoreGeneration::select();
        const auto relative = "generations/"s + std::string(generation.text());
        const std::string source(joinPath(std::string(profile.profile().data), relative));
        const std::string target(joinPath(std::string(foreign.profile().data), relative));
        require(mkpath(dirPath(target)), "Could not create private clone directory");
        for (const auto &name : listFilesWithPrefix(source, "core.sqlite"))
            require(copyFile(joinPath(source, name), joinPath(target, name)), "Could not copy synthetic Core into foreign profile");
        const auto foreignCore = take(d::CorePath::checked(foreign.profile(), generation));
        const auto denied = take(take(d::CoreStore::open(foreignCore)).ratingIntents(set.id));
        require(std::ranges::count_if(denied, [](const auto &row) { return row.target.state == State::Stale; }) == 2
            && !scanner::prepareCoreRatingMirror(foreignCore, firstIntent, attemptFirst, stageRoot),
            "Copying a local database rearmed live-installation jobs");
        require(setEnvVar("MUZAITEN_STATE_ROOT", originalRoot), "Could not reselect the original synthetic profile");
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
    auto prepared = scanner::prepareCoreRatingMirror(core, firstIntent, attemptFirst, stageRoot);
    require(prepared && prepared->prepared().file.fields.rating == std::vector<std::string>{"87"}
        && prepared->claim().witness == a.capture.witness && prepared->before().nativePath == first,
        "Intact live installation could not prepare its restarted claim");
    auto stage = std::optional(std::move(prepared).value());
    take(scanner::checkCoreRatingStage(core, *stage));
    require(fileContents(first) == original, "Preparing a rating modified the source");

    const auto nativeSecond = (second);
    struct stat mode {};
    require(lstat(nativeSecond.c_str(), &mode) == 0 && chmod(nativeSecond.c_str(), 0400) == 0
        && chmod(nativeSecond.c_str(), mode.st_mode & 0777) == 0, "Could not change only native ctime");
    const auto changedCtime = scanPathWitness(second);
    require(changedCtime && changedCtime->signature == b.capture.witness->signature
        && changedCtime->device == b.capture.witness->device && changedCtime->inode == b.capture.witness->inode
        && changedCtime != b.capture.witness && !scanner::prepareCoreRatingMirror(core, secondIntent, attemptSecond, stageRoot),
        "A changed ctime on the same inode retained rating authorization");

    const auto replacement = joinPath(scratch, "replacement.flac"s);
    require(copyFile(second, replacement), "Failed to make equal-signature replacement");
    stamp(replacement, 519394100);
    require(removeFile(second) && renamePath(replacement, second), "Failed to substitute synthetic source");
    require(scanPathWitness(second)->signature == b.capture.witness->signature
        && !scanner::prepareCoreRatingMirror(core, secondIntent, attemptSecond, stageRoot),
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
    if (hasEnvVar("MZT_TEST_RATING_SKIP_FENCE")) publish();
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
        && !scanner::prepareCoreRatingMirror(core, firstIntent, attemptFirst, stageRoot),
        "Clear did not make the old prepared stage and claim obsolete");
    stage.reset();
    require(listSubdirs(stageRoot).empty(), "Disposed stage was retained");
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
    require(!scanner::prepareCoreRatingMirror(core, zeroTarget->id, oldToken, stageRoot),
        "Retry did not release the original claim token");
    take(submit<d::CoreCommandOutcome>(*owner,
        d::CoreCommand{id("edit"), d::ChangeRatingIntent{Action::Cancel, zeroTarget->id, newToken}, {}}));
    require(!scanner::prepareCoreRatingMirror(core, zeroTarget->id, newToken, stageRoot), "Cancel retained claim authority");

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
    require(!scanner::prepareCoreRatingMirror(core, beforeSplit->id, splitClaim, stageRoot)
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
    const auto splitSelection = take(take(d::CoreStore::open(core)).ratingSelection(fourth));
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
            app.ratingSyncService()->selectTrackForRating(fourth, [&runtime, &splitTrack](Track selectedTrack, std::string error) {
                muzaiten::native::postGuarded(*runtime.loop, runtime.caller.aliveToken(), [&splitTrack, selectedTrack = std::move(selectedTrack), error = std::move(error)]() mutable {
                    require(error.empty(), "Split-alias selection failed: " + error);
                    splitTrack = std::move(selectedTrack);
                });
            });
        });
        require(nt::waitFor([&] { return splitTrack.has_value() && splitTrack->localFile.has_value(); }, 8000),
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
        require(nt::waitFor([&] { return splitAck.has_value() && splitError.has_value(); }, 10000),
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
                if (changed == first && user) acknowledged = value;
            });
        runtime.caller.post([first](AppCore &app) {
            auto *ratings = app.ratingSyncService();
            ratings->selectTrackForRating(first, [ratings](Track selectedTrack, std::string error) {
                require(error.empty(), "Fresh rating selection failed: " + error);
                ratings->applyTrackRating(selectedTrack, 99, "test");
            });
        });
        require(nt::waitFor([&] { return acknowledged.has_value(); }, 10000) && acknowledged == 99,
            "Normal isolated RuntimeHost rating did not acknowledge the committed exact value");
        require(activeScore(selection.recording) == 99, "Runtime acknowledged without the Core head");
        const auto legacyClean = await<Async::Result<bool>>([&](auto reply) {
            runtime.caller.queryValue(runtime.caller.aliveToken(), [first](AppCore &app) {
                app.ratingSyncService()->retryPending();
                app.ratingSyncService()->syncAll();
                app.ratingSyncService()->schedulePending();
                app.ratingSyncService()->applyAlbumRating("Synthetic artist", "Same Title", 100);
                return !app.database()->trackRatingSnapshot(first).hasUserRating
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
        const auto editionPath = (third);
        const auto otherPath = (second);
        const auto editionUrl = muzaiten::native::fileUrlFromLocalPath(third);
        const auto otherUrl = muzaiten::native::fileUrlFromLocalPath(second);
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
    qualifyPublicationRecoveryAndRollback(dirPath(dirPath(scratch)));
    std::cout << "Rating atomicity, crash recovery, guarded stages and RuntimeHost passed; replay " << retryMs << " ms" << std::endl;
    return 0;
}

void useRatingReview(ScanRuntime &runtime, const std::string &file, const std::string &action, const std::string &anchor = {},
    const std::string &mode = {})
{
    if (!anchor.empty()) {
        // Startup fills library metadata soon after readiness, and a fill can
        // replace the placement a selection holds. Finish it before selecting.
        runtime.caller.post([](AppCore &app) { app.scanService()->pumpMetadataFill(); });
        runtime.waitIdle();
        runtime.caller.post([anchor](AppCore &app) {
            app.ratingSyncService()->selectTrackForRating(anchor, [&app](Track track, std::string error) {
                if (!error.empty()) {
                    std::cerr << "Cannot select the rating fixture for playback: " << error << '\n';
                    return;
                }
                app.player()->resetQueue({track}, 0);
                app.player()->playAt(0, false);
            });
        });
        require(nt::waitFor([&] { return runtime.caller.player()->currentTrack().path == anchor; }, 5000),
            "The isolated player did not hold the selected recording");
    }

    const bool recordingReview = !anchor.empty();
    const Track currentTrack = recordingReview ? runtime.caller.player()->currentTrack() : Track{};
    std::string recordingId;
    std::optional<std::string> splitId;
    std::vector<d::RatingReviewRow> rows;
    std::vector<d::RatingSplitChoice> splits;

    const auto fetchReview = [&]() -> std::string {
        std::string errorOut;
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
                            errorOut = std::string(error);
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
                            errorOut = std::string(error);
                            done = true;
                        });
                    });
            });
        }
        require(nt::waitFor([&] { return done; }, 5000), "Rating review query timed out");
        return errorOut;
    };

    const std::string initialError = fetchReview();
    require(initialError.empty(), "Rating review query failed: " + initialError);

    if (mode == "split"s || mode == "earlier"s) {
        const bool previous = (mode == "earlier"s);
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
            std::string splitError;
            bool splitDone = false;
            runtime.caller.post([&, link = *chosenLink](AppCore &app) {
                app.ratingSyncService()->splitRecording(link, [&](std::string id, std::string error) mutable {
                    muzaiten::native::postGuarded(*runtime.loop, runtime.caller.aliveToken(), [&, id = std::move(id), error = std::move(error)]() mutable {
                        if (error.empty()) splitId = std::move(id);
                        splitError = std::string(error);
                        splitDone = true;
                    });
                });
            });
            require(nt::waitFor([&] { return splitDone; }, 5000), "Rating split timed out");
            require(splitError.empty(), "Rating split failed: " + splitError);
        }
        const std::string splitReviewErr = fetchReview();
        require(splitReviewErr.empty(), "Split review query failed: " + splitReviewErr);
    }

    if (action == "No differences"s) {
        require(rows.empty(), "A decided or externally changed file appeared as a fresh proposal");
        return;
    }

    std::optional<d::RatingReviewRow> matched;
    const auto findRow = [&]() -> bool {
        for (const auto &entry : rows) {
            const auto entryPath = std::string(entry.path.empty() ? entry.target.file : entry.path);
            if (entryPath != file) continue;
            if (!anchor.empty() && entry.binding.empty()) continue;
            if (mode == "split"s || mode == "earlier"s) {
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
            nt::wait(50);
            if (fetchReview().empty() && findRow()) break;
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
        if (!anchor.empty()) {
            std::optional<Track> current;
            runtime.caller.post([anchor, &runtime, &current](AppCore &app) {
                app.ratingSyncService()->selectTrackForRating(anchor, [&runtime, &current](Track track, std::string) {
                    muzaiten::native::postGuarded(*runtime.loop, runtime.caller.aliveToken(), [&current, track = std::move(track)] { current = track; });
                });
            });
            (void)nt::waitFor([&] { return current.has_value(); }, 5000);
            std::cerr << "Held placement " << describe(runtime.caller.player()->currentTrack())
                << ", current placement " << (current ? describe(*current) : std::string("unavailable")) << '\n';
        }
        for (const auto &notice : runtime.notices) std::cerr << "Runtime notice " << notice << '\n';
        throw std::runtime_error("The requested file and its captured basis were absent in review");
    }

    if (action == "Preview"s) return;

    const auto resolveRow = [&](bool write) -> std::string {
        std::string resolveError;
        bool resolveDone = false;
        runtime.caller.post([&, row = *matched, write](AppCore &app) {
            app.ratingSyncService()->resolve(row, write, [&](std::string error) {
                muzaiten::native::postGuarded(*runtime.loop, runtime.caller.aliveToken(), [&, error = std::move(error)] {
                    resolveError = std::string(error);
                    resolveDone = true;
                });
            });
        });
        require(nt::waitFor([&] { return resolveDone; }, 10000), "Rating resolve timed out");
        return resolveError;
    };

    if (action == "Refuse stale correction"s) {
        auto edited = fileContents(file);
        const auto pos = edited.find("TITLE=Rating fixture");
        require(pos != std::string::npos, "The unrelated fixture tag was missing");
        edited.replace(pos, std::string_view("TITLE=Rating fixture").size(), "TITLE=Edited fixture");
        require(writeAllFile(file, edited), "Could not edit a disposable rating fixture");
        const std::string err = resolveRow(true);
        require(err.contains("no longer matches"s),
            "An intervening unrelated tag edit was treated as correction authority");
        require(fileContents(file) == edited, "A stale correction changed the newer file");
        return;
    }

    const bool shouldApply = (action == "Apply"s || action == "Apply correction"s);
    require(shouldApply || action == "Keep file"s, "Unexpected rating review action: " + action);
    const std::string resolveErr = resolveRow(shouldApply);
    require(resolveErr.empty(), "Rating resolve failed: " + resolveErr);
    nt::wait(50);
}

std::vector<d::CatalogueItem> authority(std::string_view key, const std::string &recording,
    const std::string &origin, std::uint64_t duration);

void captureForPublication(d::DomainCoordinator &owner, const d::CorePath &path, const std::string &target)
{
    const auto root = parentDir(target);
    const auto relative = fileNameOf(target);
    const auto reader = take(d::CoreStore::open(path));
    const auto token = take(reader.fileRoot(root)).value();
    const auto placement = take(reader.filePlacement(token.root, relative)).value();
    const auto witness = scanPathWitness(target).value();
    auto scan = take(submit<d::CoreCommandOutcome>(owner, d::CoreCommand{id("edit"), d::BeginFileScan{root}, {}}));
    const auto updated = take(submit<d::CoreCommandOutcome>(owner, d::CoreCommand{id("edit"),
        d::UpdateFilePlacements{*scan.fileScan, {{relative, placement.handle.version, witness.signature, true}}}, {}}));
    Track track;
    MetadataBlob::FullMetadata full;
    require(TagReader{}.readObserved(target, witness.signature, track, full) == witness,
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
    checkPublicationStamps = hasEnvVar("MZT_CHECK_RATING_STAMPS");
    require(setEnvVar("MUZAITEN_STATE_ROOT", argv[2]), "Missing private runtime profile");
    const auto profile = StoreGeneration::select();
    if (std::string_view(argv[1]) == "--rating-publication-init") {
        const auto generation = d::GenerationId::mint();
        auto owner = open(take(d::HistoryPath::checked(profile.profile(), generation)), d::DomainOpen::InitializePair);
        owner.reset();
        ScanRuntime runtime(profile, generation);
        runtime.scan(std::string(argv[3]));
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
        captureForPublication(*owner, path.corePath(), std::string(argv[4]));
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
            const auto recording = [&](const std::string &file) {
                const std::string &name = file;
                const auto root = take(reader.fileRoot(parentDir(name))).value();
                const auto placement = take(reader.filePlacement(root.root, fileNameOf(name))).value();
                return take(reader.currentFileCapture(placement.handle.file)).value().recording;
            };
            return std::tuple{take(reader.installation()), recording(std::string(argv[4])),
                recording(std::string(argv[5]))};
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
    const auto guiStart = Clock::now();
    std::int64_t tickCount = 0, maximumGap = 0, previousTick = 0;
    muzaiten::native::NativeTimer guiPulse(*runtime.loop);
    guiPulse.setInterval(10);
    guiPulse.onTimeout([&] {
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - guiStart).count();
        maximumGap = std::max(maximumGap, now - previousTick);
        previousTick = now;
        ++tickCount;
    });
    guiPulse.start();
    if (operation == "--rating-publication-rescan") {
        runtime.scan(std::string(argv[4]), true);
        runtime.stop();
        return 0;
    }
    if (operation == "--rating-publication-followup") {
        const auto previous = take(take(d::CoreStore::open(path.corePath())).ratingReview({}));
        const auto last = previous.empty() ? 0 : previous.front().target.id;
        useRatingReview(runtime, std::string(argv[5]), std::string(argv[7]),
            std::string(argv[4]), std::string(argv[6]));
        const auto action = std::string_view(argv[7]);
        if (action == "Apply" || action == "Apply correction" || action == "Keep file") {
            const auto target = std::string(argv[5]);
            require(nt::waitFor([&] {
                const auto rows = take(take(d::CoreStore::open(path.corePath())).ratingReview({}));
                return std::ranges::any_of(rows, [&](const auto &entry) {
                    return entry.target.id > last && entry.path == target
                        && entry.target.state == (action == "Keep file" ? State::Cancelled : State::Published);
                });
            }, 15000), "The native follow-up did not complete for the selected file: " + target
                + ". Last notice: " + runtime.notice);
            require(nt::waitFor([&] {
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
        const auto file = std::string(argv[4]);
        const auto replacement = std::string(argv[5]);
        std::optional<Track> held;
        runtime.caller.post([&runtime, &held, file](AppCore &app) {
            app.ratingSyncService()->selectTrackForRating(file, [&runtime, &held](Track track, std::string error) {
                muzaiten::native::postGuarded(*runtime.loop, runtime.caller.aliveToken(), [&held, track = std::move(track), error = std::move(error)] {
                    require(error.empty(), error);
                    held = track;
                });
            });
        });
        require(nt::waitFor([&] { return held.has_value() && held->localFile.has_value(); }, 5000),
            "The selected row had no held file");
        std::filesystem::rename((replacement), (file));
        if (std::string_view(argv[6]) == "rescan") runtime.scan(parentDir(file), true);
        std::optional<RatingEditAck> result;
        runtime.caller.post([&runtime, &result, held](AppCore &app) {
            app.ratingSyncService()->applyIsolatedRating(*held, 99, [&runtime, &result](RatingEditAck reply) {
                muzaiten::native::postGuarded(*runtime.loop, runtime.caller.aliveToken(), [&result, reply = std::move(reply)] { result = reply; });
            });
        });
        require(nt::waitFor([&] { return result.has_value(); }, 5000)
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
        const auto file = std::string(argv[4]);
        runtime.scan(parentDir(file), true);
        useRatingReview(runtime, file, std::string(argv[6]));
    } else {
        const auto file = std::string(argv[4]);
        const int score = std::stoi(argv[5]);
        std::optional<RatingEditAck> result;
        runtime.caller.post([&runtime, &result, file, score](AppCore &app) {
            auto *ratings = app.ratingSyncService();
            const auto acknowledge = [&runtime, &result](RatingEditAck reply) {
                muzaiten::native::postGuarded(*runtime.loop, runtime.caller.aliveToken(), [&result, reply = std::move(reply)]() mutable { result = std::move(reply); });
            };
            ratings->selectTrackForRating(file, [ratings, score, acknowledge](Track selected, std::string error) {
                if (!error.empty()) return acknowledge({std::move(error), {}, {}, {}, -1});
                ratings->applyIsolatedRating(selected, score, acknowledge);
            });
        });
        require(nt::waitFor([&] { return result.has_value(); }, 8000), "No local rating edit acknowledgement");
        require(result->error.empty() && !result->edit.empty() && !result->recording.empty() && result->rating == score,
            "Rating action failed: " + result->error);
        edit = result->edit;
        selectedFile = result->file;
        std::cout << "edit " << edit << std::endl;
    }
    std::optional<State> terminal;
    require(nt::waitFor([&] {
        terminal = state(edit);
        if (operation == "--rating-publication-review")
            return terminal && (*terminal == State::Published || *terminal == State::Cancelled);
        return terminal && *terminal != State::Pending;
    }, 20000), "File publication did not settle. Last notice: " + runtime.notice);
    if (operation == "--rating-publication-restart") {
        // The worker is idle both before the runtime first starts it and after
        // it finishes. Recovery has run once a pass the runtime started on its
        // own, which begins with the publication journal, has completed.
        require(nt::waitFor([&] {
            const auto passes = await<Async::Result<std::uint64_t>>([&](auto reply) {
                runtime.caller.queryValue(runtime.caller.aliveToken(), [](AppCore &core) {
                    return core.ratingSyncService()->publicationPasses();
                }, std::move(reply));
            });
            return passes.ok() && *passes.value > 0;
        }, 20000), "The runtime did not run the rating worker after restart. Last notice: "
            + runtime.notice);
    }
    require(nt::waitFor([&] {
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
    nt::TempDir scratch;
    require(scratch.isValid() && setEnvVar("MUZAITEN_STATE_ROOT", joinPath(scratch, "profile"s)),
        "Missing private rating measure profile");
    const auto profile = StoreGeneration::select();
    const auto generation = d::GenerationId::mint();
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    const auto &core = path.corePath();
    auto owner = open(path, d::DomainOpen::InitializePair);
    owner.reset();
    require(mkdirOne(joinPath(dirPath(scratch), "audio"s)), "Missing private measure media directory");
    const std::string root(joinPath(scratch, "audio"s));
    const auto first = media(root, "seed.flac"s);
    retag(first, "Fanout fixture", "1", beforeCode);
    for (unsigned i = 1; i < count; ++i)
        require(copyFile(first, joinPath(root, std::to_string(i) + ".flac"s)), "Could not clone measure audio");

    double steadyMs = 0;
    std::uint64_t steadySql = 0;
    std::pair<std::uint64_t, std::uint64_t> steadyIo;
    {
        ScanRuntime runtime(profile, generation);
        runtime.scan(dirPath(root));
        capturesWritten = placementWrites = ratingSql = 0;
        measureRatingSql = true;
        const auto before = ioBytes();
        const auto start = Clock::now();
        const auto steady = runtime.scan(dirPath(root));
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
        const auto token = take(reader.fileRoot(dirPath(root)));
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
    require(setEnvVar("MUZAITEN_STATE_ROOT", argv[2]), "Missing isolated migration profile");
    const auto profile = StoreGeneration::select();
    const auto generation = take(d::GenerationId::parse(argv[3]));
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    const auto &core = path.corePath();
    const std::string mediaPath = std::string(argv[4]);
    const std::string root(parentDir(mediaPath));
    const auto name = fileNameOf(mediaPath);
    const auto old = [&] {
        auto reader = take(d::CoreStore::open(core));
        const auto token = take(reader.fileRoot(dirPath(root)));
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
        run.scan(dirPath(root), true);
        run.stop();
    }
    auto reader = take(d::CoreStore::open(core));
    const auto file = std::get<d::EditLocalRating>(edit.body).selected.file;
    const auto verified = take(reader.currentFileCapture(file));
    require(verified && verified->version > old.version && verified->witness == scanPathWitness(mediaPath)
        && verified->evidence == old.evidence && verified->archive == old.archive,
        "Equal-tag reread failed to append the native witness without replacing old evidence");
    require(take(reader.ratingIntents(edit.id)).front().target.state == d::RatingIntentState::CaptureRequired,
        "A reread rearmed an old decision");
    std::cout << "Populated previous capture upgraded and reread without rearming a job\n";
    return 0;
}

int seedHistoricalFile(const std::string &path)
{
    using enum m::RecordKind;
    const auto pair = StoreGeneration::process().selectedHistory();
    require(bool(pair), "The historical file fixture needs a selected pair");
    auto owner = open(*pair, d::DomainOpen::ExistingPair);
    const auto origin = take(take(d::CoreStore::open(pair->corePath())).installation()).writerOrigin;
    const auto recording = id("recording");
    const auto fileId = id("file");
    const auto witness = scanPathWitness((path));
    require(bool(witness), "Missing synthetic media");
    auto columns = object({{"path", text(path)}, {"title", text("Historical copy")},
        {"file_size", number(witness->signature.size)}, {"file_mtime", number(witness->signature.mtimeSeconds)},
        {"metadata_scanned", number(1)}, {"missing", number(0)}});
    write(*owner, "historical-file", {record(Recording, recording),
        record(File, fileId, {{"locator", text(muzaiten::native::fileUrlFromLocalPath(path))}}),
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

int retainedAnalysis(const std::string &path)
{
    const auto stores = StoreGeneration::process();
    require(bool(stores.selectedHistory()), "The selected fixture needs a Core and History pair");
    const auto startTime = Clock::now();
    const RadioWorkerStores worker({stores.library(false),
        stores.features(false), {}, true, stores.selectedHistory()});
    require(worker.isOpen(), worker.error());
    const auto sources = worker.sources();
    TrackScorer::Candidate candidate;
    candidate.path = path;
    sources.attachFeatures(candidate);
    const auto neighbors = sources.neighborCandidatePaths({candidate.path});
    const auto embeddings = sources.embeddingsForSession({}, {candidate});
    const auto *analysis = sources.features();
    auto vector = muzaiten::native::Json::array();
    auto matches = muzaiten::native::Json::array();
    bool acceptedOutsideTopK = false;
    if (const auto it = embeddings.find(candidate.contentGroupId); it != embeddings.end()) {
        for (const auto value : it->second) vector.push_back(value);
    }
    if (analysis) {
        for (const auto &[group, cosine] : analysis->neighborsOfGroup(candidate.contentGroupId, 100))
            matches.push_back(muzaiten::native::Json::array({static_cast<std::int64_t>(group), cosine}));
        acceptedOutsideTopK = !analysis->neighborsOfGroup(candidate.contentGroupId, 101).empty();
    }
    struct rusage usage {};
    getrusage(RUSAGE_SELF, &usage);
    const auto model = analysis ? analysis->activeSemanticGeneration() : FeatureStore::SemanticGeneration{};
    auto neighborPathsJson = muzaiten::native::Json::array();
    for (const auto &np : neighbors) neighborPathsJson.push_back(np);
    const auto elapsedNs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - startTime).count();
    const muzaiten::native::Json result = {
        {"group", static_cast<std::int64_t>(candidate.contentGroupId)}, {"energy", candidate.energy},
        {"tempo", candidate.tempoBpm}, {"vector", vector}, {"neighbors", matches},
        {"neighborPaths", neighborPathsJson}, {"checkpoint", model.checkpointSha256},
        {"capability", model.capability}, {"model", model.model},
        {"featureRevision", model.featureRevision},
        {"dimension", model.vectorDimension}, {"acceptedOutsideTopK", acceptedOutsideTopK},
        {"elapsedMs", static_cast<double>(elapsedNs) / 1.0e6}, {"peakRssKiB", static_cast<std::int64_t>(usage.ru_maxrss)},
    };
    std::cout << result.dump() << '\n';
    return 0;
}

int holdAnalysisWriter()
{
    const auto stores = StoreGeneration::process();
    FeatureStoreLock::FileLock lock(FeatureStoreLock::lockPath(stores.features(false)));
    require(lock.tryLock(0), "The fixture could not acquire the analyzer writer lock");
    std::cout << "locked" << std::endl;
    std::string response;
    std::getline(std::cin, response);
    return 0;
}

// Songs of a library that is saved, restored into an empty profile and scanned
// from the folder it was saved with. A song is found again by what the
// listener kept for it: a score, plays and a place on a playlist.
struct RestoredLibrary {
    struct Song {
        std::string name;
        unsigned score;
        bool sameSong = true;
    };
    std::vector<Song> songs{{"coded.flac", 90}, {"titled.flac", 80}, {"untagged.flac", 70},
        {"regenre.flac", 60}, {"replaced.flac", 50, false}};
    std::string root, playlist;
    std::map<std::string, std::string> recordings;

    static std::string placedFile(const d::CoreStore &core, const std::string &root, const std::string &name)
    {
        const auto token = take(core.fileRoot(root));
        require(token.has_value(), "Restored library has no scanned folder");
        const auto placement = take(core.filePlacement(token->root, name));
        require(placement.has_value(), "Restored library has no file at " + name);
        return placement->handle.file;
    }

    static std::string recordingOf(const d::CoreStore &core, const std::string &file)
    {
        const auto held = take(core.currentFileCapture(file));
        require(held.has_value(), "Restored library did not read a scanned file");
        return held->recording;
    }

    // Reads what a listener sees for every song and compares it with what was saved.
    void check(const d::HistoryPath &path, const std::string &when) const
    {
        const auto core = take(d::CoreStore::open(path.corePath()));
        const auto history = take(d::HistoryStore::open(path));
        const auto listener = take(core.installation()).listener;
        std::map<std::string, int> plays;
        for (const auto &row : take(history.recentListens(64)))
            ++plays[std::string(m::textMember(m::decodeRecord(row.entry.listen.body), "recording"))];
        const auto places = take(core.playlistOccurrences(playlist));
        require(places.size() == songs.size(), when + ": the playlist lost a place");
        for (std::size_t i = 0; i < songs.size(); ++i) {
            const auto &song = songs[i];
            const auto file = placedFile(core, root, song.name);
            const std::vector subject{recordingOf(core, file)};
            const auto group = take(core.canonical(d::AliasRelation::SameAs, subject.front()));
            const auto views = take(core.personalViews(listener, subject));
            const auto &view = views.front();
            const auto label = when + ": " + song.name;
            require(view.active.score == (song.sameSong ? std::optional(song.score) : std::nullopt),
                label + " shows the wrong score");
            const bool liked = view.preference.value == std::optional(d::Preference::Like);
            require(liked == song.sameSong, label + " shows the wrong like");
            int played = 0;
            for (const auto &member : group.members)
                if (const auto found = plays.find(member); found != plays.end()) played += found->second;
            require(played == (song.sameSong ? 1 : 0), label + " shows the wrong number of plays");

            const std::string kept(m::textMember(places[i].body, "recording"));
            require(kept == recordings.at(song.name), label + ": the playlist changed its recording");
            std::vector<std::string> local;
            for (const auto &source : take(core.recordingSources(kept)))
                if (source.kind == d::RecordingSourceKind::File) local.push_back(source.id);
            require(!song.sameSong || local == std::vector{file}, label + ": the playlist does not lead to the one scanned file");
            require(song.sameSong || !std::ranges::contains(local, file), label + ": the playlist leads to another song");
        }
    }
};

void writeCore(const d::HistoryPath &path, const char *sql)
{
    sqlite3 *raw = nullptr;
    const auto opened = sqlite3_open_v2(path.corePath().filePath().c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr);
    const auto close = nt::makeScopeGuard([&] { sqlite3_close(raw); });
    require(opened == SQLITE_OK && sqlite3_exec(raw, sql, nullptr, nullptr, nullptr) == SQLITE_OK, sqlite3_errmsg(raw));
}

int qualifyRestoredLibrary()
{
    nt::TempDir scratch;
    RestoredLibrary library;
    library.root = joinPath(scratch, "music"s);
    require(scratch.isValid() && mkdirOne(library.root), "Missing private music folder");
    const auto song = [&](const std::string &name) { return joinPath(library.root, name); };
    retag(media(library.root, "coded.flac", 330), "Coded", "1", beforeCode);
    retag(media(library.root, "titled.flac", 440), "Titled", "2", {});
    media(library.root, "untagged.flac", 550);
    retag(media(library.root, "regenre.flac", 660), "Regenre", "3", {});
    retag(media(library.root, "replaced.flac", 770), "Before", "4", {});

    const auto saved = joinPath(scratch, "saved"s);
    require(setEnvVar("MUZAITEN_STATE_ROOT", saved), "Missing private profile");
    const auto profile = StoreGeneration::select();
    const auto generation = d::GenerationId::mint();
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    auto owner = open(path, d::DomainOpen::InitializePair);
    owner.reset();
    {
        ScanRuntime scanner(profile, generation);
        scanner.scan(library.root);
        scanner.stop();
    }

    // The edition, its track and the credited artists of a tagged song.
    const auto described = [&](const d::HistoryPath &of, std::string_view name) {
        const auto file = capture(of.corePath(), library.root, name);
        return std::tuple{file.edition, *file.capture.track,
            capturedCredit(of.corePath(), file, file.capture.recording),
            capturedCredit(of.corePath(), file, file.edition)};
    };
    const auto coded = described(path, "coded.flac"), titled = described(path, "titled.flac");

    // Everything a listener keeps is stored for the recording of a file.
    {
        const auto core = take(d::CoreStore::open(path.corePath()));
        for (const auto &entry : library.songs)
            library.recordings[entry.name] = RestoredLibrary::recordingOf(core,
                RestoredLibrary::placedFile(core, library.root, entry.name));
    }
    owner = open(path, d::DomainOpen::ExistingPair);
    const auto listener = take(take(d::CoreStore::open(path.corePath())).installation()).listener;
    d::CreatePlaylist list{.name = "Every song", .description = {}, .occurrences = {}};
    std::int64_t at = 1'770'000'000'000;
    for (const auto &entry : library.songs) {
        const auto &recording = library.recordings[entry.name];
        take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{id("edit"),
            d::EditAnnotation{listener, recording, ++at, d::RatingEdit{entry.score}}, {}}));
        take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{id("edit"),
            d::EditAnnotation{listener, recording, ++at, d::PreferenceEdit{d::Preference::Like}}, {}}));
        take(submit<d::NativeListenOutcome>(*owner, d::ListenCommand{.id = id("listen"), .recording = recording,
            .at = m::encodeRecord(object({{"utc", number(static_cast<std::uint64_t>(++at))},
                {"precision", text("millisecond")}, {"anchor", text("start")}})),
            .source = {}, .expectedFrontier = {}}));
        list.occurrences.push_back({m::encodeRecord(object({
            {"display", object({{"title", text(entry.name)}})}, {"status", text("resolved")},
            {"recording", text(recording)}, {"extensions", object({})}}))});
    }
    library.playlist = *take(submit<d::CoreCommandOutcome>(*owner,
        d::CoreCommand{"keep-list", d::PlaylistCommand{list}, {}})).playlistId;
    struct RecoveryPoint {
        std::string folder;
        d::CheckpointManifest manifest;
    };
    const auto keep = [&](d::DomainCoordinator &from, const std::string &name) {
        const auto folder = joinPath(scratch, name);
        require(mkdirOne(folder) && ::chmod(folder.c_str(), 0700) == 0, "Missing private recovery folder");
        return RecoveryPoint{folder, take(await<d::CoreResult<d::CheckpointOutcome>>([&](auto done) {
            take(d::checkpoint(from, from.aliveToken(), folder, d::CheckpointMode::Advance, std::move(done)));
        })).manifest};
    };
    const auto original = keep(*owner, "recovery");
    owner.reset();

    // The saved library itself has every song connected.
    for (auto &entry : library.songs) entry.sameSong = true;
    library.check(path, "before the restore");
    library.songs.back().sameSong = false;

    // After the backup one song got another genre and another was replaced.
    retag(song("regenre.flac"), "Regenre", "3", {}, false);
    const auto aside = joinPath(scratch, "aside.flac"s);
    require(renamePath(song("replaced.flac"), aside), "Could not set a private song aside");
    retag(media(library.root, "replaced.flac", 880), "After", "4", {});

    const auto restore = [&](const RecoveryPoint &point, const std::string &name) {
        const auto destination = joinPath(scratch, name);
        const auto restored = take(d::restoreCheckpoint({.source = point.folder, .destination = destination,
            .lineage = point.manifest.lineage, .point = point.manifest.segments.back(), .operation = "restore-" + name,
            .listener = point.manifest.localListener}, {}, {}));
        require(setEnvVar("MUZAITEN_STATE_ROOT", destination), "Missing restored profile");
        return take(d::GenerationId::parse(restored.installed.installation));
    };
    const auto pathOf = [](const StoreGeneration &selected, const d::GenerationId &installed) {
        return take(d::HistoryPath::checked(selected.profile(), installed));
    };
    const auto scan = [&](const StoreGeneration &selected, const d::GenerationId &installed, bool force = false) {
        ScanRuntime scanner(selected, installed);
        scanner.scan(library.root, force);
        scanner.stop();
    };
    // Every reading of a file advances its version.
    const auto versions = [&](const d::HistoryPath &of) {
        const auto core = take(d::CoreStore::open(of.corePath()));
        std::vector<std::int64_t> result;
        for (const auto &entry : library.songs)
            result.push_back(take(core.currentFileCapture(
                RestoredLibrary::placedFile(core, library.root, entry.name)))->version);
        return result;
    };

    const auto installed = restore(original, "restored");
    const auto selected = StoreGeneration::select();
    const auto restoredPath = pathOf(selected, installed);
    scan(selected, installed);
    library.check(restoredPath, "after the first scan");
    require(described(restoredPath, "coded.flac") == coded && described(restoredPath, "titled.flac") == titled,
        "A restored song changed its edition, track or artists");
    const auto read = versions(restoredPath);
    scan(selected, installed);
    require(versions(restoredPath) == read, "An unchanged folder was read again");
    library.check(restoredPath, "after the second scan");
    scan(selected, installed, true);
    library.check(restoredPath, "after a full scan");

    // The song that was missing during these scans comes back to its path.
    require(copyFile(song("replaced.flac"), joinPath(scratch, "after.flac"s)) && removeFile(song("replaced.flac"))
        && copyFile(aside, song("replaced.flac")), "Could not put a private song back");
    scan(selected, installed);
    library.songs.back().sameSong = true;
    library.check(restoredPath, "after a missing song came back");
    library.songs.back().sameSong = false;
    require(removeFile(song("replaced.flac")) && copyFile(joinPath(scratch, "after.flac"s), song("replaced.flac")),
        "Could not replace a private song again");

    // Activation puts the same recovery point in the place of a scanned library.
    const auto active = take(d::activateCheckpointRestore({.source = original.folder,
        .destination = joinPath(scratch, "restored"s), .lineage = original.manifest.lineage,
        .point = original.manifest.segments.back(), .priorGeneration = std::string(installed.text()),
        .operation = "activate-original", .listener = original.manifest.localListener}));
    const auto activated = take(d::GenerationId::parse(active.installed.installation));
    const auto activeProfile = StoreGeneration::select();
    scan(activeProfile, activated);
    library.check(pathOf(activeProfile, activated), "after activating the recovery point");
    scan(activeProfile, activated);
    library.check(pathOf(activeProfile, activated), "after scanning an activated library");

    // A library that was scanned while the paths of its restored files were
    // unknown holds each song twice. The next scan joins the two.
    const auto split = restore(original, "split");
    const auto splitProfile = StoreGeneration::select();
    const auto splitPath = pathOf(splitProfile, split);
    writeCore(splitPath, "INSERT INTO ops_file_locator SELECT rid,'' FROM entity WHERE kind='file'");
    scan(splitProfile, split);
    {
        const auto core = take(d::CoreStore::open(splitPath.corePath()));
        for (const auto &entry : library.songs)
            require(RestoredLibrary::recordingOf(core, RestoredLibrary::placedFile(core, library.root, entry.name))
                != library.recordings[entry.name], "The split library is not split");
    }
    owner = open(splitPath, d::DomainOpen::ExistingPair);
    const auto splitPoint = keep(*owner, "split-recovery");
    owner.reset();
    writeCore(splitPath, "DELETE FROM ops_file_locator");
    scan(splitProfile, split);
    library.check(splitPath, "after joining a split library");
    const auto joined = versions(splitPath);
    scan(splitProfile, split);
    require(versions(splitPath) == joined, "A joined library was read again");
    library.check(splitPath, "after scanning a joined library");
    {
        // A new score reaches the one file that is left.
        ScanRuntime rating(splitProfile, split);
        const auto [edit, state] = rateThroughRuntime(rating, splitPath.corePath(), song("titled.flac"), 85);
        rating.stop();
        const auto rows = take(take(d::CoreStore::open(splitPath.corePath())).ratingIntents(edit));
        require(rows.size() == 1 && state == d::RatingIntentState::Published, "A joined song left a rating for a missing file");
        library.songs[1].score = 85;
    }
    library.check(splitPath, "after rating a joined song");
    library.songs[1].score = 80;

    // A recovery point of a split library names two recordings for each path.
    const auto again = restore(splitPoint, "again");
    const auto againProfile = StoreGeneration::select();
    scan(againProfile, again);
    library.check(pathOf(againProfile, again), "after restoring a split library");
    std::cout << "Restored library keeps scores, likes, plays and playlists across scans\n";
    return 0;
}

int scanExternal(char **argv)
{
    require(setEnvVar("MUZAITEN_STATE_ROOT", argv[2]), "Missing isolated process profile");
    ScanRuntime run(StoreGeneration::select(), take(d::GenerationId::parse(argv[3])));
    require(run.scan(std::string(argv[4])).indexed == std::stoll(argv[5]),
        "External threaded caller did not commit the expected captures");
    run.stop();
    return 0;
}

void creditAndSlotCorrections(const StoreGeneration &profile, const d::HistoryPath &path,
    const d::GenerationId &generation, const std::string &scratch)
{
    const auto &core = path.corePath();
    require(mkdirOne(joinPath(scratch, "credits"s)), "Could not create credit fixture directory");
    const std::string root(joinPath(scratch, "credits"s));
    const auto a = media(root, "change.flac"s);
    const auto b = media(root, "independent.flac"s);
    retagCredits(a, "1", {"Beech", "Cedar"}, "Beech & Cedar", 120000000);
    retag(b, "1", "1", beforeCode);
    Captured initial, independent;
    {
        ScanRuntime run(profile, generation);
        run.scan(dirPath(root));
        initial = capture(core, dirPath(root), "change.flac");
        independent = capture(core, dirPath(root), "independent.flac");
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
    const auto next = nt::runProcess(selfExePath(), {"--scan-external",
        profile.profile().root, generation.text(), root, "2"}, 30000);
    require(next.ok(),
        "Retags did not reach a fresh threaded process (exit " + std::to_string(next.exitCode)
        + "): " + next.stderrData);

    Captured moved;
    std::string withdrawal;
    {
        ScanRuntime run(profile, generation);
        moved = capture(core, dirPath(root), "change.flac");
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
        auto changedIndependent = capture(core, dirPath(root), "independent.flac");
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
        const auto prior = capture(core, dirPath(root), "independent.flac");
        stamp(b, 400000000);
        require(run.scan(dirPath(root)).indexed == 2, "Both files must receive a verified tag read");
        require(capture(core, dirPath(root), "independent.flac").capture.evidence == prior.capture.evidence,
            "Identical tags created new file evidence while settling a deferred slot");
        require(take(take(d::CoreStore::open(core)).linkHeads(slotKey(independent))).state == m::LinkState::Inactive,
            "A resolved deferral left an obsolete scanner acceptance");
        const auto inserted = capture(core, dirPath(root), "change.flac");
        const auto credits = capturedCredits(core, inserted, inserted.capture.recording);
        require(credits.size() == 3 && credits[0].first == "Ash" && credits[0].second != oldCredits[0].second
            && credits[0].second != oldCredits[1].second && credits[1] == oldCredits[1] && credits[2] == oldCredits[0],
            "Insertion disturbed retained artist IDs");
        require(inserted.capture.track == moved.capture.track, "Missing position metadata negated an affirmative slot");
        retagCredits(a, "1", {"Cedar"}, "Cedar", 510000000, beforeCode);
        run.scan(dirPath(root));
        const auto returned = capture(core, dirPath(root), "change.flac");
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
        run.scan(dirPath(root));
        const auto corrected = capture(core, dirPath(root), "change.flac");
        require(capturedCredit(core, corrected, corrected.capture.recording) == oldCredits[1].second,
            "A uniquely identified name correction lost its artist ID");
        retagCredits(a, "1", {"Cedar Edited"}, "Cedar Edited", 710000000, afterCode);
        run.scan(dirPath(root));
        const auto contradictory = capture(core, dirPath(root), "change.flac");
        require(capturedCredit(core, contradictory, contradictory.capture.recording) != oldCredits[1].second
            && capturedCredit(core, returned, returned.capture.recording) == oldCredits[1].second,
            "A contradictory identifier reused an artist or modified historical evidence");
        retagCredits(a, "1", {"Cedar Edited", "Cedar Edited"}, "Cedar Edited & Cedar Edited", 810000000);
        run.scan(dirPath(root));
        const auto duplicate = capture(core, dirPath(root), "change.flac");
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
        require(mkdirOne(joinPath(scratch, "slot-conflict"s)), "Could not create slot-conflict fixture directory");
        const std::string conflictRoot(joinPath(scratch, "slot-conflict"s));
        const auto ancestorFile = media(conflictRoot, "ancestor-conflict.flac"s);
        const auto preExistingFile = media(conflictRoot, "preexisting-conflict.flac"s);
        const auto setDisc = [](const std::string &filePath, const char *title, const char *disc) {
            TagLib::FileRef ref((filePath).c_str(), false);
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
            run.scan(dirPath(conflictRoot));
            ancDisc1 = capture(core, dirPath(conflictRoot), "ancestor-conflict.flac");
            preDisc1 = capture(core, dirPath(conflictRoot), "preexisting-conflict.flac");
            const auto s1Heads = take(take(d::CoreStore::open(core)).linkHeads(slotKey(ancDisc1)));
            require(s1Heads.state == m::LinkState::Accepted && s1Heads.heads.ids.size() == 1,
                "Expected single initial scanner acceptance on disc 1");
            origScannerHead = s1Heads.heads.ids.front();

            // Bounce disc 1 -> disc 2 -> disc 1 so the scanner holds a fresh accepted revision S3
            // descended from its original acceptance S1.
            setDisc(ancestorFile, "Ancestor Conflict", "2");
            run.scan(dirPath(conflictRoot), true);
            require(take(take(d::CoreStore::open(core)).linkHeads(slotKey(ancDisc1))).state == m::LinkState::Inactive,
                "Expected disc 1 slot to become Inactive after disc 2 scan");
            setDisc(ancestorFile, "Ancestor Conflict", "1");
            run.scan(dirPath(conflictRoot), true);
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
                run.scan(dirPath(conflictRoot), pass > 1);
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
        const auto reaffirmedFile = media(conflictRoot, "reaffirmed-withdrawal.flac"s);
        {
            TagLib::FileRef ref((reaffirmedFile).c_str(), false);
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
            run.scan(dirPath(conflictRoot));
            reaffirmedDisc1 = capture(core, dirPath(conflictRoot), "reaffirmed-withdrawal.flac");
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
            TagLib::FileRef ref((reaffirmedFile).c_str(), false);
            require(!ref.isNull(), "Could not retag reaffirmed-withdrawal fixture to disc 2");
            auto props = ref.file()->properties();
            props.replace("DISCNUMBER", TagLib::StringList("2"));
            require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                "Could not save reaffirmed-withdrawal disc 2 tags");
        }
        {
            ScanRuntime run(profile, generation);
            run.scan(dirPath(conflictRoot), true);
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
            run.scan(dirPath(conflictRoot), true);
            const auto resolved = take(take(d::CoreStore::open(core)).linkHeads(slotKey(reaffirmedDisc1)));
            require(resolved.state == m::LinkState::Inactive,
                "Identical scan failed to retire deferred slot after reaffirmed independent withdrawal");
            const auto [editId, ratingState] = rateThroughRuntime(run, core, reaffirmedFile, 91);
            require(!editId.empty() && ratingState == d::RatingIntentState::Published,
                "Native rating failed after reaffirmed independent withdrawal cleared obsolete slot");
            TagLib::FileRef ref((reaffirmedFile).c_str(), false);
            require(!ref.isNull() && ref.file()->properties().value("RATING") == TagLib::StringList("91"),
                "Native rating did not persist RATING=91 after reaffirmed independent withdrawal");
            run.stop();
        }
    }
}

void setting(ScanRuntime &runtime, std::string key, std::string value)
{
    const auto outcome = await<Async::Result<bool>>([&](auto reply) {
        runtime.caller.queryValue(runtime.caller.aliveToken(), [key, value](AppCore &core) {
            return core.database()->setSetting(key, value);
        }, std::move(reply));
    });
    require(outcome.ok() && *outcome.value, "Could not configure the selected scanner binding rule");
}

std::string recordingKey(const std::string &number)
{
    return "musicbrainz-recording:" + number;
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

std::string digest(const std::string &path)
{
    const auto data = nt::readFile(path);
    require(data.has_value(), "Missing private media digest");
    return nt::sha256Hex(*data);
}

std::filesystem::path localBindingBundle(const d::HistoryPath &source, const std::string &scratch,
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

    const std::filesystem::path bundle = joinPath(scratch, "local-binding.mlb"s);
    m::writeCheckedDocument(m::Carrier::Mlb, header, records, bundle, context, true);
    return bundle;
}

d::GenerationId restoreBindingBundle(const char *bridge, const std::string &root, const std::filesystem::path &bundle,
    const d::GenerationId *source = nullptr)
{
    std::vector<std::string> args{"restore", root, bundle.native()};
    if (source) args.push_back(source->text());
    const auto process = nt::runProcess(std::string(bridge), std::move(args), 20000);
    require(process.ok(), "Native private bridge restore failed: " + process.stderrData);
    const auto output = muzaiten::native::parseJsonObject(process.stdoutData);
    return take(d::GenerationId::parse(output ? muzaiten::native::getString(*output, "generation") : std::string{}));
}

void qualifyRestoration(const StoreGeneration &profile, const std::string &scratch, const std::string &album,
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
    const auto local = restoreBindingBundle(bridge, std::string(profile.profile().root), bundle, &former);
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
        setting(restored, "core.binding.restored-binding/1"s, "false"s);
        restored.scan(dirPath(album));
        expect(lookup(restored.caller, window, {}, {}).decisions, 0, rt::SourceReason::Unavailable, "");
        setting(restored, "core.binding.restored-binding/1"s, "true"s);
        restored.scan(dirPath(album));
        const auto present = capture(localPath.corePath(), dirPath(album), "b.flac");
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
    const auto foreignRoot = joinPath(scratch, "foreign"s);
    require(mkpath(foreignRoot), "Missing private foreign profile");
    require(::chmod(foreignRoot.c_str(), 0700) == 0,
        "Foreign profile is not private");
    const auto foreign = restoreBindingBundle(bridge, foreignRoot, bundle);
    require(setEnvVar("MUZAITEN_STATE_ROOT", (foreignRoot)), "Cannot select the separate private profile");
    const auto foreignProfile = StoreGeneration::select();
    ScanRuntime foreignRuntime(foreignProfile, foreign);
    foreignRuntime.scan(dirPath(album), false, false, true);
    expect(lookup(foreignRuntime.caller, window, {}, {}).decisions, 0, rt::SourceReason::Unavailable, "");
    foreignRuntime.stop();
    verifyReadOnly();

    require(setEnvVar("MUZAITEN_STATE_ROOT", (std::string(profile.profile().root))),
        "Cannot reselect the local restored profile");
    const auto target = joinPath(album, "b.flac"s);
    const auto other = joinPath(album, "a.flac"s);
    const auto outside = joinPath(album, "c.flac"s);
    const auto untouched = std::pair{digest(other), digest(outside)};
    ScanRuntime restored(profile, local);
    // Persisting a queued restored file whose Track carries only localFile
    // must record the inherited recording rather than the provisional scanner
    // recording so rating selection and Apply remain authorized.
    const auto restoredPresent = capture(localPath.corePath(), dirPath(album), "b.flac");
    {
        const auto witness = scanPathWitness((target));
        require(witness.has_value(), "Restored fixture witness missing");
        Track bare;
        bare.path = target;
        bare.localFile = LocalFileIdentity{
            restoredPresent.placement.handle.file, restoredPresent.placement.handle.version, *witness};
        std::optional<bool> flushed;
        restored.caller.post([bare, &restored, &flushed](AppCore &app) {
            app.player()->resetQueue({bare}, 0);
            app.queueSession()->flushCoreQueue([&restored, &flushed](bool ok) {
                muzaiten::native::postGuarded(*restored.loop, restored.caller.aliveToken(), [&flushed, ok] { flushed = ok; });
            });
        });
        require(nt::waitFor([&] { return flushed.has_value(); }, 8000) && *flushed,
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
    useRatingReview(restored, target, "Apply"s, target, "restored"s);
    require(nt::waitFor([&] {
        const auto rating = take(d::CoreStore::open(localPath.corePath()));
        const auto page = take(rating.ratingReview({}));
        return std::ranges::any_of(page, [&](const auto &entry) {
            return entry.path == target && entry.target.state == d::RatingIntentState::Published;
        });
    }, 15000), "Fresh native Apply did not publish the restored copy: " + restored.notice);
    restored.stop();
    {
        const auto provisionalAfterStop = coreSql(profile, local,
            "SELECT count(*) FROM occurrence o JOIN identity r ON r.rid=o.recording_rid WHERE r.public_id=?1",
            {restoredPresent.capture.recording});
        require(provisionalAfterStop.size() == 1 && provisionalAfterStop[0][0] == "0",
            "Rating review queue persistence referenced the provisional scanner recording");
    }
    {
        TagLib::FileRef file((target).c_str());
        require(!file.isNull() && file.properties().value("RATING").toString() == TagLib::String("87")
            && std::pair{digest(other), digest(outside)} == untouched,
            "Fresh native Apply changed another restored file or published a different rating");
    }

    // Verify rating publication retained content proofs, advanced ops_binding_source,
    // kept the restored file in SourceIndex, unwedged MBID grouping, and preserved
    // rating selection on MBID-grouped positioned restored files.
    const auto verifyContentAndSource = [&](const std::string &mediaPath, const std::string &rootPath, const char *relativeName) {
        const auto current = capture(localPath.corePath(), rootPath, relativeName);
        const auto expectedHex = digest(mediaPath);
        struct stat rootStat {};
        require(lstat((rootPath).c_str(), &rootStat) == 0, "Missing media root stat");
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

    const auto ratedFirst = verifyContentAndSource(target, dirPath(album), "b.flac");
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
        grouped.scan(dirPath(album));
        const auto bucketRows = coreSql(profile, local,
            "SELECT pending, reason FROM ops_binding_work WHERE scope='recording' AND subject=?1", {mbidKey});
        require(bucketRows.size() == 1 && bucketRows[0][0] == std::string("0")
            && bucketRows[0][1] == std::string("qualified"),
            "MBID bucket remained wedged after rating a restored file");
        const auto coreReader = take(d::CoreStore::open(localPath.corePath()));
        const auto group = take(coreReader.canonical(d::AliasRelation::SameAs, original.capture.recording));
        require(std::ranges::binary_search(group.members, ratedFirst.capture.recording),
            "MBID bucket did not group restored and live scanner recordings");
        const auto selection = take(coreReader.ratingSelection(target));
        require(selection.has_value() && selection->file == ratedFirst.placement.handle.file,
            "MBID-grouped positioned restored file failed ratingSelection with BindingConflict");
        const auto [groupedEdit, groupedState] = rateThroughRuntime(grouped, localPath.corePath(), target, 95);
        require(groupedState == d::RatingIntentState::NeedsApply,
            "Expected NeedsApply after MBID grouping expanded the restored file's bindings, got "
            + std::to_string(static_cast<int>(groupedState)));
        useRatingReview(grouped, target, "Apply"s);
        const bool appliedGrouped = nt::waitFor([&] {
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
            detail += " notices: " + joinStrings(grouped.notices, " | ");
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
        TagLib::FileRef reRated((target).c_str());
        require(!reRated.isNull() && reRated.properties().value("RATING").toString() == TagLib::String("98"),
            "MBID-grouped positioned restored file did not publish direct re-rating");
    }
    const auto ratedSecond = verifyContentAndSource(target, dirPath(album), "b.flac");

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
        const auto expectedHex = digest(target);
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
        require(!take(take(d::CoreStore::open(localPath.corePath())).ratingSelection(target)).has_value(),
            "Genuine competing edition on restored file was not rejected");
        {
            auto owner = open(localPath, d::DomainOpen::ExistingPair);
            write(*owner, "retract-competing-edition", {link(id("link"), install.writerOrigin,
                ratedSecond.placement.handle.file, "file-of", competingTrack, "retracted", competingLink)});
        }
        require(take(take(d::CoreStore::open(localPath.corePath())).ratingSelection(target)).has_value(),
            "Retracting independent competing edition did not restore rating selection");

        const auto extraScannerSlotLink = id("link");
        {
            auto owner = open(localPath, d::DomainOpen::ExistingPair);
            write(*owner, "independent-second-edition", {link(extraScannerSlotLink, install.writerOrigin,
                ratedSecond.placement.handle.file, "file-of", *ratedSecond.capture.track)});
        }
        require(!take(take(d::CoreStore::open(localPath.corePath())).ratingSelection(target)).has_value(),
            "Independent non-scanner support on scanner edition beside restored edition was not rejected");
    }
    std::cout << "Fresh native Apply published only the selected restored copy and preserved proofs, SourceIndex, MBID grouping and restore" << std::endl;
}

void qualifyMovedAndRatedBindings(const std::string &scratch)
{
    const auto restoreRoot = nt::ScopedEnv::preserve("MUZAITEN_STATE_ROOT");
    const auto area = joinPath(scratch, "moved-rated"s);
    const auto mediaRoot = area + "/music"s;
    const auto subDirPath = mediaRoot + "/sub"s;
    require(mkpath(area + "/profile"s) && mkpath(subDirPath), "Missing moved-rated fixture dirs");
    require(setEnvVar("MUZAITEN_STATE_ROOT", (area + "/profile"s)), "Cannot isolate moved-rated profile");

    const auto profile = StoreGeneration::select();
    const auto generation = d::GenerationId::mint();
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    const auto &corePath = path.corePath();
    auto owner = open(path, d::DomainOpen::InitializePair);
    owner.reset();

    const std::string subDir(subDirPath);
    const auto ungrouped = media(subDir, "ungrouped.flac"s);
    const auto grouped = media(subDir, "grouped.flac"s);
    const auto plain = media(subDir, "plain.flac"s);
    retag(ungrouped, "Ungrouped Move Track", "1", {});
    retag(grouped, "Grouped Move Track", "2", afterCode);
    retag(plain, "Plain Conflict Track", "3", {});

    Captured initialUngrouped, initialGrouped, initialPlain;
    {
        ScanRuntime runtime(profile, generation);
        setting(runtime, "core.binding.local-move/1"s, "true"s);
        setting(runtime, "core.binding.recording-mbid-bucket/1"s, "true"s);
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
        require(lstat((mediaRoot).c_str(), &rootStat) == 0, "Missing media root stat");
        const auto ratedHex = digest(ungrouped);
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
    const auto movedUngrouped = joinPath(subDir, "ungrouped-moved.flac"s);
    const auto movedGrouped = joinPath(subDir, "grouped-moved.flac"s);
    require(renamePath(ungrouped, movedUngrouped) && renamePath(grouped, movedGrouped),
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
            const auto sel = take(reader.ratingSelection(movedUngrouped));
            require(sel.has_value() && sel->recording == initialUngrouped.capture.recording
                && sel->file == afterMoveUngrouped.placement.handle.file,
                "Ungrouped local-move/1 file failed ratingSelection");
            const auto groupedSel = take(reader.ratingSelection(movedGrouped));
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
            TagLib::FileRef checkTags((p).c_str());
            require(!checkTags.isNull()
                && checkTags.properties().value("RATING").toString() == TagLib::String(expectedRating),
                "Moved file rating was not written to disk");
            const auto updated = capture(corePath, mediaRoot, name);
            const auto hex = digest(p);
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
    const auto movedUngrouped2 = joinPath(subDir, "ungrouped-moved-2.flac"s);
    const auto movedGrouped2 = joinPath(subDir, "grouped-moved-2.flac"s);
    require(renamePath(movedUngrouped, movedUngrouped2) && renamePath(movedGrouped, movedGrouped2),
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
            const auto sel2 = take(reader.ratingSelection(movedUngrouped2));
            require(sel2.has_value() && sel2->recording == initialUngrouped.capture.recording
                && sel2->file == secondMoveUngrouped.placement.handle.file,
                "Second verified move made ungrouped rated file unselectable");
            const auto groupedSel2 = take(reader.ratingSelection(movedGrouped2));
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
        TagLib::FileRef check2((movedUngrouped2).c_str());
        require(!check2.isNull() && check2.properties().value("RATING").toString() == TagLib::String("64"),
            "Second-move rating was not written to disk");
        expect(lookup(runtime.caller, ungroupedWindow, {}, {}).decisions, 0, rt::SourceReason::LocalAlternative,
            secondMoveUngrouped.placement.handle.file);
        runtime.stop();
    }

    // Negative controls: independent support on an intermediate moved placement prevents both silent bypass and retirement.
    for (const auto *kind : {"file-of", "plays-recording", "plays-recording-same", "listing-of",
             "listing-of-track", "same-as", "same-as-track", "annotation", "occurrence", "rating-act", "ext-about"}) {
        const std::string tag(kind);
        const auto compA = media(subDir, "comp-"s + tag + "-a.flac"s);
        retag(compA, ("Competing " + std::string(kind)).c_str(), "1", {});
        {
            ScanRuntime runtime(profile, generation);
            runtime.scan(mediaRoot);
            runtime.stop();
        }
        if (std::string_view(kind) == "rating-act") {
            ScanRuntime runtime(profile, generation);
            setting(runtime, "core.binding.local-move/1"s, "false"s);
            runtime.stop();
        }
        const auto compB = joinPath(subDir, "comp-"s + tag + "-b.flac"s);
        require(renamePath(compA, compB), "Could not move competing-chain fixture A->B");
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
            setting(runtime, "core.binding.local-move/1"s, "true"s);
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
        require(!take(take(d::CoreStore::open(corePath)).ratingSelection(compB)).has_value(),
            std::string("Independent intermediate support (") + kind + ") stayed selectable before next move");
        const auto compC = joinPath(subDir, "comp-"s + tag + "-c.flac"s);
        require(renamePath(compB, compC), "Could not move competing-chain fixture B->C");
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
            require(!take(take(d::CoreStore::open(corePath)).ratingSelection(compC)).has_value()
                && carries(trk) && (trackOnly || carries(rec)),
                std::string("Independent intermediate support (") + kind + ") was retired across move");
            runtime.stop();
        }
    }

    // Scanner admits the exact published output (both proof-bearing and proof-less) before recovery settles,
    // plus negative control preserving independent replacements.
    {
        namespace scanner = muzaiten::scanner;
        const auto stageRoot = area + "/race-stages"s;
        require(mkpath(stageRoot) && chmod((stageRoot).c_str(), 0700) == 0,
            "Missing scanner-race stage root");
        const auto runScannerCapture = [&](d::DomainCoordinator &writer, const std::string &filePath,
            const std::string &relPath, bool withProof) {
            const auto reader = take(d::CoreStore::open(corePath));
            const auto rootToken = take(reader.fileRoot(mediaRoot));
            require(rootToken.has_value(), "Missing scanner root for scanner-before-settlement fixture");
            const auto beforePlacement = take(reader.filePlacement(rootToken->root, relPath));
            require(beforePlacement.has_value(), "Missing placement for scanner-before-settlement fixture");
            const auto liveWitness = scanPathWitness(filePath);
            require(liveWitness.has_value(), "Missing live witness for scanner-before-settlement fixture");
            const auto scan = take(submit<d::CoreCommandOutcome>(writer,
                d::CoreCommand{id("edit"), d::BeginFileScan{mediaRoot}, {}}));
            require(scan.fileScan.has_value(), "Could not start scanner-race scan");
            const auto placed = take(submit<d::CoreCommandOutcome>(writer,
                d::CoreCommand{id("edit"), d::UpdateFilePlacements{*scan.fileScan,
                    {{relPath, beforePlacement->handle.version, liveWitness->signature, true}}}, {}}));
            require(placed.filePlacements.size() == 1, "Could not advance placement in scanner race");
            Track track;
            MetadataBlob::FullMetadata meta;
            const auto readWitness = TagReader().readObserved(filePath, liveWitness->signature, track, meta);
            require(readWitness && readWitness == liveWitness, "Could not read tags in scanner race");
            const auto encoded = MetadataBlob::encode(meta);
            track.fullMetadataBlob = encoded.data;
            track.fullMetadataRawSize = encoded.rawSize;
            std::shared_ptr<const d::binding::FileContentProof> proof;
            if (withProof) {
                proof = d::binding::FileContentProof::readVerified(mediaRoot, relPath,
                    *liveWitness, track, digest(filePath));
                require(proof != nullptr, "Could not build proof-bearing scanner capture");
            }
            take(submit<d::CoreCommandOutcome>(writer, d::CoreCommand{id("edit"),
                d::CompleteFileCapture{{*scan.fileScan, relPath, placed.filePlacements.front(), liveWitness->signature},
                    *liveWitness, muzaiten::scanner::fileTagCaptureFromTrack(track), std::move(proof)}, {}}));
            take(submit<d::CoreCommandOutcome>(writer, d::CoreCommand{id("edit"),
                d::FinishFileScan{*scan.fileScan, true, ScanRootAvailability::Available, {}}, {}}));
        };

        for (const bool withProof : {true, false}) {
            const std::string prefix = withProof ? "race-proof"s : "race-proofless"s;
            const auto srcPath = media(subDir, prefix + "-a.flac"s);
            retag(srcPath, withProof ? "Race Proof Track" : "Race Proofless Track", "1", {});
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto orig = capture(corePath, mediaRoot, ("sub/" + prefix + "-a.flac"));
            const auto dstRel = ("sub/" + prefix + "-b.flac");
            const auto dstPath = joinPath(subDir, prefix + "-b.flac"s);
            require(renamePath(srcPath, dstPath), "Could not move scanner-race fixture");
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto movedCap = capture(corePath, mediaRoot, dstRel);
            const rt::SourceWindow raceWindow{rt::SourceOccurrence{prefix, orig.capture.recording,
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
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot);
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
            const auto publishedHex = digest(dstPath);
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(nt::waitFor([&] {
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
            require(lstat((mediaRoot).c_str(), &rootStat) == 0, "Missing media root stat");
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
            require(listRatingEditDirs(subDir).empty(),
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
            const std::string prefix = withProof ? "bounce-proof"s : "bounce-proofless"s;
            const auto srcPath = media(subDir, prefix + "-a.flac"s);
            retag(srcPath, withProof ? "Bounce Proof Track" : "Bounce Proofless Track", "1", {});
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto orig = capture(corePath, mediaRoot, ("sub/" + prefix + "-a.flac"));
            const auto dstRel = ("sub/" + prefix + "-b.flac");
            const auto dstPath = joinPath(subDir, prefix + "-b.flac"s);
            require(renamePath(srcPath, dstPath), "Could not move bounce fixture");
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto movedCap = capture(corePath, mediaRoot, dstRel);
            const rt::SourceWindow bounceWindow{rt::SourceOccurrence{prefix, orig.capture.recording,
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
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot);
                require(stage.has_value(), "Could not prepare bounce rating mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare bounce publication");
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish bounce file");
                const auto saved = area + "/saved-"s + prefix;
                const auto stranger = media(dirPath(area), "stranger-"s + prefix + ".flac"s, 550);
                retag(stranger, "Independent Interim Capture", "8", {});
                require(renamePath(dstPath, saved) && renamePath(stranger, dstPath),
                    "Could not swap interim stranger into bounce target");
                runScannerCapture(*writer, dstPath, dstRel, withProof);
                strangerRecording = capture(corePath, mediaRoot, dstRel).capture.recording;
                require(renamePath(dstPath, stranger) && renamePath(saved, dstPath),
                    "Could not restore published inode for bounce recovery");
            }
            const auto publishedHex = digest(dstPath);
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(nt::waitFor([&] {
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
                const auto sel = take(take(d::CoreStore::open(corePath)).ratingSelection(dstPath));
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
        const auto readPlainCapture = [&](const std::string &root, std::string_view rel) -> PlainCapture {
            const auto reader = take(d::CoreStore::open(corePath));
            const auto token = take(reader.fileRoot(root));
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
                const std::string tag = "plain-bounce-"s
                    + (positioned ? "pos" : "unpos") + "-" + (recaptureOutput ? "recap" : "norecap");
                const auto relPath = ("sub/" + tag + ".flac");
                const auto targetPath = joinPath(subDir, tag + ".flac"s);
                media(subDir, tag + ".flac"s);
                if (positioned) {
                    const auto title = ("Plain Bounce Positioned " + tag);
                    retag(targetPath, title.c_str(), "1", {});
                } else {
                    TagLib::FileRef ref((targetPath).c_str(), false);
                    require(!ref.isNull(), "Could not open unpositioned plain-bounce fixture");
                    TagLib::PropertyMap props;
                    const auto title = ("Plain Bounce Unpositioned " + tag);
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
                const rt::SourceWindow origWindow{rt::SourceOccurrence{tag, original.recording,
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
                    auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot);
                    require(stage.has_value(), "Could not prepare plain-bounce rating mirror");
                    auto pub = scanner::RatingFilePublication::prepare(*stage);
                    require(pub.has_value(), "Could not prepare plain-bounce publication");
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                    }));
                    require(pub->publish() == scanner::RatingFilePublication::State::Published,
                        "Could not publish plain-bounce fixture");
                    const auto saved = area + "/saved-"s + tag + ".flac"s;
                    const auto stranger = media(dirPath(area), "stranger-"s + tag + ".flac"s);
                    retag(stranger, "Different Plain Bounce Song", "7", {});
                    require(renamePath(targetPath, saved) && renamePath(stranger, targetPath),
                        "Could not swap stranger into plain-bounce target");
                    runScannerCapture(*writer, targetPath, relPath, false);
                    strangerRecording = readPlainCapture(mediaRoot, relPath).recording;
                    require(strangerRecording != original.recording,
                        "Stranger scan did not detach from original recording");
                    require(renamePath(targetPath, stranger) && renamePath(saved, targetPath),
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
                    require(nt::waitFor([&] {
                        const auto rows = coreSql(profile, generation,
                            "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                            "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                            {std::to_string(intentId)});
                        return rows.size() == 1 && rows[0][0] == std::string("12") && rows[0][1] == std::string("1");
                    }, 10000), "Plain-bounce recovery did not settle Published (" + tag + ")");
                    waitRatingIdle(runtime);
                    require(listRatingEditDirs(subDir).empty(),
                        "Plain-bounce recovery did not retire side directory");
                    const auto recovered = readPlainCapture(mediaRoot, relPath);
                    require(recovered.recording == original.recording
                        && recovered.track == original.track
                        && recovered.edition == original.edition,
                        "Plain-bounce recovery lost original recording or edition (" + tag + ")");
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
            const auto targetPath = joinPath(subDir, "plain-independent-retract.flac"s);
            media(subDir, "plain-independent-retract.flac"s);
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
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot);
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
                require(pathExists(backupPath),
                    "Refused settlement retired recovery original after independent retraction");
                runtime.stop();
            }
            // Close out the negative-control journal and staging directory before subsequent fixtures.
            if (!backupPath.empty()) unlink(backupPath.c_str());
            for (const auto &side : listRatingEditDirs(subDir))
                removeRecursively(joinPath(subDir, side));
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
            const auto targetPath = joinPath(subDir, "same-ms-independent-retract.flac"s);
            media(subDir, "same-ms-independent-retract.flac"s);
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
            const std::int64_t targetAt = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count() + 600000;
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto install = take(take(d::CoreStore::open(corePath)).installation());
                const auto outcome = take(submit<d::CoreCommandOutcome>(*writer, ratingCommand(corePath, targetPath, id("edit"), 87)));
                intentId = outcome.ratingTargets.front().id;
                attemptId = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptId,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot);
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
                const auto dbPath = joinPath(std::string(profile.profile().data), 
                    "generations/"s + std::string(generation.text()) + "/core.sqlite"s);
                sqlite3 *raw = nullptr;
                require(sqlite3_open_v2((dbPath).c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK,
                    "Cannot open Core SQLite to align replacement capture timestamp");
                const auto closeDb = nt::makeScopeGuard([&] { sqlite3_close(raw); });
                sqlite3_stmt *stmt = nullptr;
                require(sqlite3_prepare_v2(raw,
                    "UPDATE ops_file_capture SET observed_at=?1 WHERE file_rid=(SELECT rid FROM identity WHERE public_id=?2)",
                    -1, &stmt, nullptr) == SQLITE_OK, sqlite3_errmsg(raw));
                const auto finalize = nt::makeScopeGuard([&] { sqlite3_finalize(stmt); });
                require(sqlite3_bind_int64(stmt, 1, targetAt - 1) == SQLITE_OK
                    && sqlite3_bind_text(stmt, 2, original.file.data(), static_cast<int>(original.file.size()), SQLITE_TRANSIENT) == SQLITE_OK
                    && sqlite3_step(stmt) == SQLITE_DONE
                    && sqlite3_changes(raw) == 1, "Failed to pin prior observed_at for same-millisecond test");
            }
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto saved = area + "/saved-same-ms.flac"s;
                const auto stranger = media(dirPath(area), "stranger-same-ms.flac"s);
                retag(stranger, "Same Millisecond Stranger", "8", {});
                require(renamePath(targetPath, saved) && renamePath(stranger, targetPath),
                    "Could not swap stranger for same-millisecond test");
                runScannerCapture(*writer, targetPath, relPath, false);
                const auto after = coreSql(profile, generation,
                    "SELECT c.observed_at, c.recording FROM ops_file_capture c JOIN identity i ON i.rid=c.file_rid WHERE i.public_id=?1",
                    {original.file});
                require(after.size() == 1 && after[0][0] == std::to_string(targetAt) && after[0][1] != original.recording,
                    "Replacement scanner capture did not share the exact millisecond timestamp with independent retraction");
                require(renamePath(targetPath, stranger) && renamePath(saved, targetPath),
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
                require(pathExists(backupPath),
                    "Refused same-millisecond recovery retired side/original");
                runtime.stop();
            }
            if (!backupPath.empty()) unlink(backupPath.c_str());
            for (const auto &side : listRatingEditDirs(subDir))
                removeRecursively(joinPath(subDir, side));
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
            const auto targetPath = joinPath(subDir, "retarget-play-a.flac"s);
            const auto otherPath = joinPath(subDir, "retarget-play-b.flac"s);
            media(subDir, "retarget-play-a.flac"s);
            retag(targetPath, "Retarget Play Original", "1", {});
            media(subDir, "retarget-play-b.flac"s);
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
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot);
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
                require(pathExists(backupPath),
                    "Refused retarget settlement retired side/original");
                runtime.stop();
            }
            if (!backupPath.empty()) unlink(backupPath.c_str());
            for (const auto &side : listRatingEditDirs(subDir))
                removeRecursively(joinPath(subDir, side));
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
            const auto targetPath = joinPath(subDir, "retained-disc-loss.flac"s);
            media(subDir, "retained-disc-loss.flac"s);
            retag(targetPath, "Retained Track Disc Loss", "1", {});
            {
                TagLib::FileRef ref((targetPath).c_str(), false);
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
                TagLib::FileRef ref((targetPath).c_str(), false);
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
                require(listRatingEditDirs(subDir).empty(),
                    "Ordinary rating after DISCNUMBER removal did not retire side/original");
                {
                    TagLib::FileRef ref((targetPath).c_str(), false);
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
                    TagLib::FileRef ref((targetPath).c_str(), false);
                    require(!ref.isNull() && ref.file()->properties().value("RATING") == TagLib::StringList("90"),
                        "Subsequent rating after DISCNUMBER removal did not write RATING=90");
                }
                runtime.stop();
            }
        }

        // Temporarily unavailable scan root returning between publication and settlement must not settle
        // Published or retire side/original until an available scan clears ops_file_root_unavailable.
        {
            const auto unavailRoot = area + "/unavail-root"s;
            const auto awayRoot = area + "/unavail-root-away"s;
            require(mkpath(unavailRoot), "Missing unavailable-root fixture directory");
            const auto unavailFile = media(dirPath(unavailRoot), "track.flac"s);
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
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot);
                require(stage.has_value(), "Could not prepare unavailable-root rating mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare unavailable-root publication");
                backupPath = pub->originalBackupPath();
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish unavailable-root fixture");
                require(renamePath(unavailRoot, awayRoot), "Could not move unavailable root away");
                const auto scan = take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{id("edit"),
                    d::BeginFileScan{unavailRoot}, {}}));
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{id("edit"),
                    d::FinishFileScan{*scan.fileScan, false, ScanRootAvailability::Unavailable, {}}, {}}));
                require(renamePath(awayRoot, unavailRoot), "Could not restore unavailable root directory");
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
                require(pathExists(backupPath),
                    "Recovery retired side/original while scan root remained unavailable");
                require(coreSql(profile, generation,
                    "SELECT count(*) FROM ops_file_root_unavailable u JOIN ops_file_root r ON r.root=u.root "
                    "WHERE r.absolute_path=?1", {unavailRoot})[0][0] == std::string("1"),
                    "Expected ops_file_root_unavailable to remain set before an available scan");
                expect(lookup(runtime.caller, unavailWindow, {}, {}).decisions, 0, rt::SourceReason::Unavailable, "");
                require(!take(take(d::CoreStore::open(corePath)).ratingSelection(unavailFile)).has_value(),
                    "Unavailable root remained selectable for rating before an available scan");
                require(std::ranges::none_of(runtime.notices, [](const std::string &msg) {
                    return msg.contains(std::string_view("\xe2\x80\x94"));
                }), "Unavailable-root notice contained an em-dash");

                // Completing an available scan clears ops_file_root_unavailable and wakes rating recovery.
                runtime.scan(unavailRoot);
                require(nt::waitFor([&] {
                    const auto rows = coreSql(profile, generation,
                        "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                        "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                        {std::to_string(intentId)});
                    return rows.size() == 1 && rows[0][0] == std::string("12") && rows[0][1] == std::string("1");
                }, 10000), "Available root scan did not settle deferred Published journal");
                waitRatingIdle(runtime);
                require(listRatingEditDirs(unavailRoot).empty(),
                    "Deferred recovery after available scan did not retire side directory");
                require(coreSql(profile, generation,
                    "SELECT count(*) FROM ops_file_root_unavailable u JOIN ops_file_root r ON r.root=u.root "
                    "WHERE r.absolute_path=?1", {unavailRoot})[0][0] == std::string("0"),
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
            const auto rootA = area + "/cross-root-a"s;
            const auto awayA = area + "/cross-root-a-away"s;
            const auto rootB = area + "/cross-root-b"s;
            require(mkpath(rootA) && mkpath(rootB), "Missing cross-root fixture directories");
            const auto fileA = media(dirPath(rootA), "a.flac"s);
            const auto fileB = media(dirPath(rootB), "b.flac"s);
            retag(fileA, "Cross Root Track A", "1", {});
            retag(fileB, "Cross Root Track B", "2", {});
            for (const auto &target : {fileA, fileB}) {
                TagLib::FileRef ref((target).c_str(), false);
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
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentA, attemptA, stageRoot);
                require(stage.has_value(), "Could not prepare cross-root A mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare cross-root A publication");
                backupA = pub->originalBackupPath();
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish cross-root A fixture");
                require(renamePath(rootA, awayA), "Could not move cross-root A away");
                const auto scan = take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{id("edit"),
                    d::BeginFileScan{rootA}, {}}));
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{id("edit"),
                    d::FinishFileScan{*scan.fileScan, false, ScanRootAvailability::Unavailable, {}}, {}}));
                require(renamePath(awayA, rootA), "Could not restore cross-root A directory");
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
                require(listRatingEditDirs(rootB).empty(),
                    "Root B rating did not retire its side directory");
                {
                    TagLib::FileRef ref((fileB).c_str(), false);
                    require(!ref.isNull() && ref.file()->properties().value("RATING") == TagLib::StringList("91"),
                        "Root B physical tag did not update to 91 while root A was unavailable");
                }
                const auto rowAWhileUnavailable = coreSql(profile, generation,
                    "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                    "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                    {std::to_string(intentA)});
                require(rowAWhileUnavailable.size() == 1 && rowAWhileUnavailable[0][0] == std::string("0")
                    && rowAWhileUnavailable[0][1] == std::string("0")
                    && pathExists(backupA),
                    "Root A did not remain deferred with side/original intact while unavailable");

                // Scanning root A available must unblock and settle A cleanly.
                runtime.scan(rootA);
                require(nt::waitFor([&] {
                    const auto rows = coreSql(profile, generation,
                        "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                        "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                        {std::to_string(intentA)});
                    return rows.size() == 1 && rows[0][0] == std::string("12") && rows[0][1] == std::string("1");
                }, 10000), "Available scan of root A did not settle deferred journal after root B completed");
                waitRatingIdle(runtime);
                require(listRatingEditDirs(rootA).empty(),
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
                auto stage = scanner::prepareCoreRatingMirror(corePath, blockedIntentA, blockedAttemptA, stageRoot);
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
                    TagLib::FileRef ref((fileB).c_str(), false);
                    require(!ref.isNull() && ref.file()->properties().value("RATING") == TagLib::StringList("95"),
                        "Root B physical tag did not update to 95 while root A was retraction-blocked");
                }
                const auto rowABlocked = coreSql(profile, generation,
                    "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                    "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                    {std::to_string(blockedIntentA)});
                require(rowABlocked.size() == 1 && rowABlocked[0][0] == std::string("0")
                    && rowABlocked[0][1] == std::string("0")
                    && pathExists(blockedBackupA),
                    "Retraction-blocked root A did not remain deferred with side/original intact");
                runtime.stop();
            }
            if (!blockedBackupA.empty()) unlink(blockedBackupA.c_str());
            for (const auto &side : listRatingEditDirs(rootA))
                removeRecursively(joinPath(rootA, side));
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
            const auto targetPath = joinPath(subDir, "competing-file-of-a.flac"s);
            const auto otherPath = joinPath(subDir, "competing-file-of-b.flac"s);
            media(subDir, "competing-file-of-a.flac"s);
            retag(targetPath, "Competing FileOf Track A", "1", {});
            media(subDir, "competing-file-of-b.flac"s);
            retag(otherPath, "Competing FileOf Track B", "2", {});
            {
                TagLib::FileRef ref((targetPath).c_str(), false);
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
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot);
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
                require(pathExists(backupPath),
                    "Refused competing file-of settlement retired side/original");
                require(!take(take(d::CoreStore::open(corePath)).ratingSelection(targetPath)).has_value(),
                    "Ambiguous file with competing live file-of link remained selectable");
                runtime.stop();
            }
            if (!backupPath.empty()) unlink(backupPath.c_str());
            for (const auto &side : listRatingEditDirs(subDir))
                removeRecursively(joinPath(subDir, side));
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
            const auto pathA = joinPath(subDir, "aliased-tracks-a.flac"s);
            const auto pathB = joinPath(subDir, "aliased-tracks-b.flac"s);
            media(subDir, "aliased-tracks-a.flac"s);
            retag(pathA, "Aliased Track A", "1", {});
            media(subDir, "aliased-tracks-b.flac"s);
            retag(pathB, "Aliased Track B", "2", {});
            {
                TagLib::FileRef ref((pathA).c_str(), false);
                require(!ref.isNull(), "Could not open aliased-track A fixture for initial rating");
                auto props = ref.file()->properties();
                props.replace("RATING", TagLib::StringList("85"));
                props.replace("FMPS_RATING", TagLib::StringList("0.85"));
                require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                    "Could not write initial rating on aliased-track A fixture");
            }
            const auto fenceRelA = std::string("sub/aliased-fence-a.flac");
            const auto fenceRelB = std::string("sub/aliased-fence-b.flac");
            const auto fencePathA = joinPath(subDir, "aliased-fence-a.flac"s);
            const auto fencePathB = joinPath(subDir, "aliased-fence-b.flac"s);
            media(subDir, "aliased-fence-a.flac"s);
            retag(fencePathA, "Aliased Fence A", "1", {});
            media(subDir, "aliased-fence-b.flac"s);
            retag(fencePathB, "Aliased Fence B", "2", {});
            {
                TagLib::FileRef ref((fencePathA).c_str(), false);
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
            const auto staleSelection = take(take(d::CoreStore::open(corePath)).ratingSelection(pathA));
            require(staleSelection.has_value(), "Expected selectable file before track alias ambiguity");
            const auto bytesBeforeA = digest(pathA);
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto install = take(take(d::CoreStore::open(corePath)).installation());
                write(*writer, id("edit"), {link(id("link"), install.writerOrigin,
                    *capA.track, "same-as", *capB.track, "accepted")});
                require(!take(take(d::CoreStore::open(corePath)).ratingSelection(pathA)).has_value(),
                    "Pre-existing track alias ambiguity remained selectable for rating");
                const auto rejected = submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{id("edit"),
                    d::EditLocalRating{*staleSelection, 123, {87u}}, {}});
                require(!rejected && rejected.error().code == d::CoreErrorCode::StaleRevision,
                    "Pre-existing track alias ambiguity was not rejected during rating authorization");
            }
            require(digest(pathA) == bytesBeforeA,
                "Rejected pre-existing track alias ambiguity modified FLAC bytes on disk");
            {
                TagLib::FileRef ref((pathA).c_str(), false);
                require(!ref.isNull() && ref.file()->properties().value("RATING") == TagLib::StringList("85"),
                    "Rejected pre-existing track alias ambiguity altered RATING tag");
            }
            require(coreSql(profile, generation,
                "SELECT count(*) FROM ops_rating_intent i JOIN identity f ON f.rid=i.file_rid WHERE f.public_id=?1",
                {capA.file})[0][0] == std::string("0"),
                "Rejected pre-existing track alias ambiguity created a rating intent");
            require(listRatingEditDirs(subDir).empty(),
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
                auto stage = scanner::prepareCoreRatingMirror(corePath, fenceIntent, fenceAttempt, stageRoot);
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
                TagLib::FileRef ref((fencePathA).c_str(), false);
                require(!ref.isNull() && ref.file()->properties().value("RATING") == TagLib::StringList("85"),
                    "Fenced track alias ambiguity altered RATING tag");
            }
            require(listRatingEditDirs(subDir).empty(),
                "Fenced track alias ambiguity left staging behind");
        }

        // Reconciling a bounce while DISCNUMBER is absent must recover the original position-to-track
        // and position-to-release assignments so restoring DISCNUMBER=1 preserves the track, release,
        // accepted file-of link, and edition-pinned Original playback.
        {
            const auto relPath = std::string("sub/rebound-disc-restore.flac");
            const auto targetPath = joinPath(subDir, "rebound-disc-restore.flac"s);
            media(subDir, "rebound-disc-restore.flac"s);
            retag(targetPath, "Rebound Disc Restore Track", "1", {});
            {
                TagLib::FileRef ref((targetPath).c_str(), false);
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
                TagLib::FileRef ref((targetPath).c_str(), false);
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
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot);
                require(stage.has_value(), "Could not prepare rebound-disc-restore rating mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare rebound-disc-restore publication");
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish rebound-disc-restore fixture");

                const auto savedPublished = area + "/saved-rebound-disc.flac"s;
                const auto strangerPath = area + "/stranger-rebound-disc.flac"s;
                const auto ffmpeg = nt::runProcess("ffmpeg", {"-v"s, "error"s, "-f"s, "lavfi"s,
                    "-i"s, "sine=frequency=829:sample_rate=48000"s,
                    "-t"s, "0.35"s, "-threads"s, "1"s, "-c:a"s, "flac"s, strangerPath}, 10000);
                require(ffmpeg.ok(),
                    "Could not create different-media stranger for rebound-disc-restore test");
                {
                    TagLib::FileRef ref((strangerPath).c_str(), false);
                    require(!ref.isNull(), "Could not tag stranger for rebound-disc-restore test");
                    TagLib::PropertyMap props;
                    props.insert("TITLE", TagLib::String("Different Piece Stranger"));
                    require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                        "Could not save stranger tags for rebound-disc-restore test");
                }
                require(renamePath(targetPath, savedPublished) && renamePath(strangerPath, targetPath),
                    "Could not swap stranger into rebound-disc-restore path");
                runScannerCapture(*writer, targetPath, relPath, true);
                const auto duringBounce = readPlainCapture(mediaRoot, relPath);
                require(duringBounce.recording != initial.capture.recording && !duringBounce.track.has_value(),
                    "Different-media bounce did not temporarily detach original capture");
                require(renamePath(targetPath, strangerPath) && renamePath(savedPublished, targetPath),
                    "Could not restore published inode for rebound-disc-restore test");
                removeFile(strangerPath);
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(nt::waitFor([&] {
                    const auto rows = coreSql(profile, generation,
                        "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                        "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                        {std::to_string(intentId)});
                    return rows.size() == 1 && rows[0][0] == std::string("12") && rows[0][1] == std::string("1");
                }, 10000), "Bounce recovery without DISCNUMBER did not settle Published (12, 1)");
                waitRatingIdle(runtime);
                require(listRatingEditDirs(subDir).empty(),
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
                    TagLib::FileRef ref((targetPath).c_str(), false);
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
            const auto targetPath = joinPath(subDir, std::string(stem + ".flac"));
            media(subDir, std::string(stem + ".flac"));
            retag(targetPath, contestTrack ? "Contested Interim Track" : "Contested Interim Recording", "1", {});
            {
                TagLib::FileRef ref((targetPath).c_str(), false);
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
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot);
                require(stage.has_value(), "Could not prepare contested-interim rating mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare contested-interim publication");
                backupPath = pub->originalBackupPath();
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish contested-interim fixture");

                const auto savedPublished = area + "/saved-"s + std::string(stem) + ".flac"s;
                const auto strangerPath = area + "/stranger-"s + std::string(stem) + ".flac"s;
                const auto ffmpeg = nt::runProcess("ffmpeg", {"-v"s, "error"s, "-f"s, "lavfi"s,
                    "-i"s, contestTrack ? "sine=frequency=761:sample_rate=48000"s : "sine=frequency=733:sample_rate=48000"s,
                    "-t"s, "0.35"s, "-threads"s, "1"s, "-c:a"s, "flac"s, strangerPath}, 10000);
                require(ffmpeg.ok(),
                    "Could not create different-media stranger for contested-interim test");
                {
                    TagLib::FileRef ref((strangerPath).c_str(), false);
                    require(!ref.isNull(), "Could not tag stranger for contested-interim test");
                    TagLib::PropertyMap props;
                    props.insert("TITLE", TagLib::String("Contested Interim Stranger"));
                    props.insert("ALBUM", TagLib::String("Contested Interim Album"));
                    props.insert("DISCNUMBER", TagLib::String("1"));
                    props.insert("TRACKNUMBER", TagLib::String("1"));
                    require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                        "Could not save stranger tags for contested-interim test");
                }
                require(renamePath(targetPath, savedPublished) && renamePath(strangerPath, targetPath),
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
                require(renamePath(targetPath, strangerPath) && renamePath(savedPublished, targetPath),
                    "Could not restore published inode for contested-interim test");
                removeFile(strangerPath);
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
                require(pathExists(backupPath),
                    "Refused conflicted interim recovery deleted side/original");
                runtime.stop();
            }
            if (!backupPath.empty()) unlink(backupPath.c_str());
            for (const auto &side : listRatingEditDirs(subDir))
                removeRecursively(joinPath(subDir, side));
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
            const auto targetPath = joinPath(subDir, "multidisc-bounce-restore.flac"s);
            media(subDir, "multidisc-bounce-restore.flac"s);
            retag(targetPath, "MultiDisc Bounce Track", "1", {});
            {
                TagLib::FileRef ref((targetPath).c_str(), false);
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
                TagLib::FileRef ref((targetPath).c_str(), false);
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
                TagLib::FileRef ref((targetPath).c_str(), false);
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
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot);
                require(stage.has_value(), "Could not prepare multidisc-bounce rating mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare multidisc-bounce publication");
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish multidisc-bounce fixture");

                const auto savedPublished = area + "/saved-multidisc.flac"s;
                const auto strangerPath = area + "/stranger-multidisc.flac"s;
                const auto ffmpeg = nt::runProcess("ffmpeg", {"-v"s, "error"s, "-f"s, "lavfi"s,
                    "-i"s, "sine=frequency=919:sample_rate=48000"s,
                    "-t"s, "0.35"s, "-threads"s, "1"s, "-c:a"s, "flac"s, strangerPath}, 10000);
                require(ffmpeg.ok(),
                    "Could not create different-media stranger for multidisc-bounce test");
                {
                    TagLib::FileRef ref((strangerPath).c_str(), false);
                    require(!ref.isNull(), "Could not tag stranger disc 1 for multidisc-bounce test");
                    TagLib::PropertyMap props;
                    props.insert("TITLE", TagLib::String("MultiDisc Stranger"));
                    props.insert("ALBUM", TagLib::String("MultiDisc Stranger Album"));
                    props.insert("DISCNUMBER", TagLib::String("1"));
                    props.insert("TRACKNUMBER", TagLib::String("1"));
                    require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                        "Could not save stranger disc 1 tags for multidisc-bounce test");
                }
                require(renamePath(targetPath, savedPublished) && renamePath(strangerPath, targetPath),
                    "Could not swap stranger into multidisc-bounce path");
                runScannerCapture(*writer, targetPath, relPath, true);
                const auto strangerD1 = readPlainCapture(mediaRoot, relPath);
                require(strangerD1.recording != disc1.capture.recording && strangerD1.track.has_value()
                    && *strangerD1.track != *disc1.capture.track,
                    "Stranger disc 1 capture did not detach from original recording and track");
                strangerDisc1Track = *strangerD1.track;
                {
                    TagLib::FileRef ref((targetPath).c_str(), false);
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
                require(renamePath(targetPath, strangerPath) && renamePath(savedPublished, targetPath),
                    "Could not restore published inode for multidisc-bounce test");
                removeFile(strangerPath);
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(nt::waitFor([&] {
                    const auto rows = coreSql(profile, generation,
                        "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                        "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                        {std::to_string(intentId)});
                    return rows.size() == 1 && rows[0][0] == std::string("12") && rows[0][1] == std::string("1");
                }, 10000), "Multi-disc bounce recovery did not settle Published (12, 1)");
                waitRatingIdle(runtime);
                require(listRatingEditDirs(subDir).empty(),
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
                    TagLib::FileRef ref((targetPath).c_str(), false);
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
                    TagLib::FileRef ref((targetPath).c_str(), false);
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
                    TagLib::FileRef ref((targetPath).c_str(), false);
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
            const auto otherPath = joinPath(subDir, "matching-other.flac"s);
            const auto acceptedRel = std::string("sub/matching-compete-accepted.flac");
            const auto acceptedPath = joinPath(subDir, "matching-compete-accepted.flac"s);
            const auto conflictedRel = std::string("sub/matching-compete-conflicted.flac");
            const auto conflictedPath = joinPath(subDir, "matching-compete-conflicted.flac"s);
            const auto cancelRel = std::string("sub/matching-cancel-compete.flac");
            const auto cancelPath = joinPath(subDir, "matching-cancel-compete.flac"s);
            const auto supersedeRel = std::string("sub/matching-supersede-compete.flac");
            const auto supersedePath = joinPath(subDir, "matching-supersede-compete.flac"s);
            const auto healthyRel = std::string("sub/matching-healthy-peer.flac");
            const auto healthyPath = joinPath(subDir, "matching-healthy-peer.flac"s);
            const auto makeRated = [&](const std::string &name, const char *title, const char *trackNo) {
                const auto filePath = joinPath(subDir, name);
                media(subDir, name);
                retag(filePath, title, trackNo, {});
                TagLib::FileRef ref((filePath).c_str(), false);
                require(!ref.isNull(), "Could not open matching-eligibility fixture");
                auto props = ref.file()->properties();
                props.replace("RATING", TagLib::StringList("85"));
                props.replace("FMPS_RATING", TagLib::StringList("0.85"));
                require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                    "Could not write initial 85 rating on matching-eligibility fixture");
                return filePath;
            };
            makeRated("matching-other.flac"s, "Matching Other", "1");
            makeRated("matching-compete-accepted.flac"s, "Matching Compete Accepted", "2");
            makeRated("matching-compete-conflicted.flac"s, "Matching Compete Conflicted", "3");
            makeRated("matching-cancel-compete.flac"s, "Matching Cancel Compete", "4");
            makeRated("matching-supersede-compete.flac"s, "Matching Supersede Compete", "5");
            makeRated("matching-healthy-peer.flac"s, "Matching Healthy Peer", "6");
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
                const auto stageMatching = [&](const std::string &targetPath, std::string &attemptOut) {
                    const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                        ratingCommand(corePath, targetPath, id("edit"), 85)));
                    const auto intentId = outcome.ratingTargets.front().id;
                    attemptOut = id("edit");
                    take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptOut,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                    auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptOut, stageRoot);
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
                require(nt::waitFor([&] {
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
                const auto targetPath = joinPath(subDir, std::string(stem + ".flac"));
                media(subDir, std::string(stem + ".flac"));
                const auto title = std::string(contestTrack ? "Contested Retracted Track " : "Contested Retracted Recording ")
                    + (rescanBeforeRecovery ? "rescan" : "direct");
                retag(targetPath, title.c_str(), "1", {});
                {
                    TagLib::FileRef ref((targetPath).c_str(), false);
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
                std::string backupDigest;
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
                    auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot);
                    require(stage.has_value(), "Could not prepare contested-retracted rating mirror");
                    auto pub = scanner::RatingFilePublication::prepare(*stage);
                    require(pub.has_value(), "Could not prepare contested-retracted publication");
                    backupPath = pub->originalBackupPath();
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                    }));
                    require(pub->publish() == scanner::RatingFilePublication::State::Published,
                        "Could not publish contested-retracted fixture");
                    backupDigest = digest(backupPath);

                    const auto savedPublished = area + "/saved-"s + std::string(stem) + ".flac"s;
                    const auto strangerPath = area + "/stranger-"s + std::string(stem) + ".flac"s;
                    const auto freq = contestTrack
                        ? (rescanBeforeRecovery ? "sine=frequency=821:sample_rate=48000"s : "sine=frequency=811:sample_rate=48000"s)
                        : (rescanBeforeRecovery ? "sine=frequency=797:sample_rate=48000"s : "sine=frequency=787:sample_rate=48000"s);
                    const auto ffmpeg = nt::runProcess("ffmpeg", {"-v", "error", "-f", "lavfi",
                        "-i", freq, "-t", "0.35", "-threads", "1", "-c:a", "flac", strangerPath}, 10000);
                    require(ffmpeg.ok(),
                        "Could not create stranger for contested-retracted test");
                    {
                        TagLib::FileRef ref((strangerPath).c_str(), false);
                        require(!ref.isNull(), "Could not tag stranger for contested-retracted test");
                        TagLib::PropertyMap props;
                        props.insert("TITLE", TagLib::String("Contested Retracted Stranger"));
                        props.insert("ALBUM", TagLib::String("Contested Retracted Album"));
                        props.insert("DISCNUMBER", TagLib::String("1"));
                        props.insert("TRACKNUMBER", TagLib::String("1"));
                        require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                            "Could not save stranger tags for contested-retracted test");
                    }
                    require(renamePath(targetPath, savedPublished) && renamePath(strangerPath, targetPath),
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
                    require(renamePath(targetPath, strangerPath) && renamePath(savedPublished, targetPath),
                        "Could not restore published inode for contested-retracted test");
                    removeFile(strangerPath);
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
                    require(pathExists(backupPath)
                        && digest(backupPath) == backupDigest,
                        "Refused contested-retracted recovery removed or modified side/original");
                    runtime.stop();
                }
                if (!backupPath.empty()) unlink(backupPath.c_str());
                for (const auto &side : listRatingEditDirs(subDir))
                    removeRecursively(joinPath(subDir, side));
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
            const auto offlineRoot = area + "/offline-unavail-root"s;
            const auto awayOfflineRoot = area + "/offline-unavail-root-away"s;
            const auto peerRoot = area + "/offline-unavail-peer"s;
            require(mkpath(offlineRoot) && mkpath(peerRoot),
                "Missing offline-unavailable fixture directories");
            const auto makeOfflineRated = [&](const std::string &dir, const std::string &name, const char *title, const char *trackNo) {
                const auto filePath = media(dirPath(dir), name);
                retag(filePath, title, trackNo, {});
                TagLib::FileRef ref((filePath).c_str(), false);
                require(!ref.isNull(), "Could not open offline-unavailable fixture for initial rating");
                auto props = ref.file()->properties();
                props.replace("RATING", TagLib::StringList("85"));
                props.replace("FMPS_RATING", TagLib::StringList("0.85"));
                require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                    "Could not write initial 85 rating on offline-unavailable fixture");
                return filePath;
            };
            const auto matchingFile = makeOfflineRated(offlineRoot, "matching-noop.flac"s, "Offline Matching", "1");
            const auto publishedFile = makeOfflineRated(offlineRoot, "published-write.flac"s, "Offline Published", "2");
            const auto cancelFile = makeOfflineRated(offlineRoot, "cancelled-noop.flac"s, "Offline Cancelled", "3");
            const auto supersedeFile = makeOfflineRated(offlineRoot, "superseded-noop.flac"s, "Offline Superseded", "4");
            const auto peerFile = makeOfflineRated(peerRoot, "peer.flac"s, "Available Peer", "5");
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(offlineRoot);
                runtime.scan(peerRoot);
                runtime.stop();
            }
            const auto matchingDigestBefore = digest(matchingFile);
            std::int64_t matchingIntent = 0, publishedIntent = 0, cancelIntent = 0, supersedeIntent = 0;
            std::string publishedSideRel;
            std::string backupDigest;
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto stageMatching = [&](const std::string &filePath, std::string &attemptOut) {
                    const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                        ratingCommand(corePath, filePath, id("edit"), 85)));
                    const auto intentId = outcome.ratingTargets.front().id;
                    attemptOut = id("edit");
                    take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptOut,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                    auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptOut, stageRoot);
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
                auto stage = scanner::prepareCoreRatingMirror(corePath, publishedIntent, pubAttempt, stageRoot);
                require(stage.has_value(), "Could not prepare offline Published mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare offline Published publication");
                const auto backupPath = pub->originalBackupPath();
                publishedSideRel = relativePathOf(offlineRoot, backupPath);
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish offline Published fixture");
                backupDigest = digest(backupPath);

                // Move the entire scan root away and mark it unavailable before restarting the worker.
                require(renamePath(offlineRoot, awayOfflineRoot), "Could not move offline scan root away");
                const auto scan = take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{id("edit"),
                    d::BeginFileScan{offlineRoot}, {}}));
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{id("edit"),
                    d::FinishFileScan{*scan.fileScan, false, ScanRootAvailability::Unavailable, {}}, {}}));
            }
            const auto awayBackupPath = joinPath(awayOfflineRoot, std::string(publishedSideRel));
            require(pathExists(awayBackupPath) && digest(awayBackupPath) == backupDigest,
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
                    TagLib::FileRef ref((peerFile).c_str(), false);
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
                require(pathExists(awayBackupPath) && digest(awayBackupPath) == backupDigest,
                    "Offline unavailable deferral altered side/original");
                require(std::ranges::none_of(runtime.notices, [](const std::string &msg) {
                    return msg.contains(std::string_view("\xe2\x80\x94"));
                }), "Offline unavailable deferral notice contained an em-dash");

                // Return the exact same directory and run an available scan: both journals must settle cleanly.
                require(renamePath(awayOfflineRoot, offlineRoot), "Could not return offline scan root directory");
                runtime.scan(offlineRoot);
                require(nt::waitFor([&] {
                    const auto matchStatus = queryIntent(matchingIntent);
                    const auto pubStatus = queryIntent(publishedIntent);
                    return matchStatus.size() == 1 && matchStatus[0][0] == std::string("11") && matchStatus[0][1] == std::string("1")
                        && pubStatus.size() == 1 && pubStatus[0][0] == std::string("12") && pubStatus[0][1] == std::string("1");
                }, 10000), "Returning offline root and running available scan did not settle Matching and Published");
                waitRatingIdle(runtime);
                require(listRatingEditDirs(offlineRoot).empty(),
                    "Settled Published journal after offline root return did not retire side/original");
                require(digest(matchingFile) == matchingDigestBefore,
                    "Recovered Matching no-op modified FLAC bytes on disk");
                {
                    TagLib::FileRef refM((matchingFile).c_str(), false);
                    TagLib::FileRef refP((publishedFile).c_str(), false);
                    require(!refM.isNull() && refM.file()->properties().value("RATING") == TagLib::StringList("85")
                        && !refP.isNull() && refP.file()->properties().value("RATING") == TagLib::StringList("87"),
                        "Recovered offline root files did not preserve expected RATING tags");
                }
                require(coreSql(profile, generation,
                    "SELECT count(*) FROM ops_file_root_unavailable u JOIN ops_file_root r ON r.root=u.root "
                    "WHERE r.absolute_path=?1", {offlineRoot})[0][0] == std::string("0"),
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
            const auto silentOfflineRoot = area + "/silent-offline-root"s;
            const auto silentOfflineAway = area + "/silent-offline-root-away"s;
            const auto silentPeerRoot = area + "/silent-offline-peer"s;
            const auto accessibleRoot = area + "/accessible-conflict-control"s;
            require(mkpath(silentOfflineRoot) && mkpath(silentPeerRoot) && mkpath(accessibleRoot),
                "Missing silent-offline fixture directories");
            const auto makeRated = [&](const std::string &dir, const std::string &name, const char *title, const char *trackNo) {
                const auto filePath = media(dirPath(dir), name);
                retag(filePath, title, trackNo, {});
                TagLib::FileRef ref((filePath).c_str(), false);
                require(!ref.isNull(), "Could not open silent-offline fixture for initial rating");
                auto props = ref.file()->properties();
                props.replace("RATING", TagLib::StringList("85"));
                props.replace("FMPS_RATING", TagLib::StringList("0.85"));
                require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                    "Could not write initial 85 rating on silent-offline fixture");
                return filePath;
            };
            const auto offMatch = makeRated(silentOfflineRoot, "match.flac"s, "Silent Offline Match", "1");
            const auto offPub = makeRated(silentOfflineRoot, "pub.flac"s, "Silent Offline Pub", "2");
            const auto offCancel = makeRated(silentOfflineRoot, "cancel.flac"s, "Silent Offline Cancel", "3");
            const auto offSupersede = makeRated(silentOfflineRoot, "supersede.flac"s, "Silent Offline Supersede", "4");
            const auto peerTrack = makeRated(silentPeerRoot, "peer.flac"s, "Silent Offline Peer", "5");
            const auto ctlMissingMatch = makeRated(accessibleRoot, "missing-match.flac"s, "Missing Match Control", "6");
            const auto ctlMissingPub = makeRated(accessibleRoot, "missing-pub.flac"s, "Missing Pub Control", "7");
            const auto ctlReplacedPub = makeRated(accessibleRoot, "replaced-pub.flac"s, "Replaced Pub Control", "8");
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
            std::string offPubDigest, offPubBackupDigest;
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto stageNoOp = [&](const std::string &filePath, std::string &attemptOut) {
                    const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                        ratingCommand(corePath, filePath, id("edit"), 85)));
                    const auto intentId = outcome.ratingTargets.front().id;
                    attemptOut = id("edit");
                    take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptOut,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                    auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptOut, stageRoot);
                    require(stage.has_value(), "Could not prepare silent-offline no-op mirror");
                    auto pub = scanner::RatingFilePublication::prepare(*stage);
                    require(pub.has_value() && !pub->hasStage(), "Expected no-op manifest for silent-offline test");
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                    }));
                    return intentId;
                };
                const auto stagePublished = [&](const std::string &filePath, std::string &attemptOut, std::string &backupOut) {
                    const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                        ratingCommand(corePath, filePath, id("edit"), 87)));
                    const auto intentId = outcome.ratingTargets.front().id;
                    attemptOut = id("edit");
                    take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptOut,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                    auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptOut, stageRoot);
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
                offPubSideRel = relativePathOf(silentOfflineRoot, offPubBackup);
                offPubDigest = digest(offPub);
                offPubBackupDigest = digest(offPubBackup);

                ctlMissingMatchIntent = stageNoOp(ctlMissingMatch, ctlMissMatchAttempt);
                ctlMissingPubIntent = stagePublished(ctlMissingPub, ctlMissPubAttempt, ctlMissingBackup);
                ctlReplacedPubIntent = stagePublished(ctlReplacedPub, ctlRepPubAttempt, ctlReplacedBackup);

                // Move the entire library root away WITHOUT recording any ops_file_root_unavailable row.
                require(renamePath(silentOfflineRoot, silentOfflineAway),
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
                require(removeFile(ctlMissingMatch) && removeFile(ctlMissingPub),
                    "Could not remove accessible-root control files");
                const auto extRep = media(dirPath(area), "accessible-ext-rep.flac"s);
                retag(extRep, "Accessible External Replacement", "9", {});
                require(std::rename((extRep).c_str(), (ctlReplacedPub).c_str()) == 0,
                    "Could not replace accessible-root control file");
            }
            const auto awayBackupPath = joinPath(silentOfflineAway, std::string(offPubSideRel));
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
                    TagLib::FileRef ref((peerTrack).c_str(), false);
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
                require(pathExists(awayBackupPath) && digest(awayBackupPath) == offPubBackupDigest,
                    "Silent-offline deferral disturbed side/original");

                // Accessible-root controls must still settle genuinely as ExternalConflict (15, 1).
                for (const auto ctlId : {ctlMissingMatchIntent, ctlMissingPubIntent, ctlReplacedPubIntent}) {
                    const auto row = queryIntent(ctlId);
                    require(row.size() == 1 && row[0][0] == std::string("15") && row[0][1] == std::string("1"),
                        "Accessible-root missing or replaced file did not settle as ExternalConflict (15, 1)");
                }
                require(pathExists(ctlMissingBackup)
                    && pathExists(ctlReplacedBackup),
                    "Accessible-root ExternalConflict did not preserve side/original");

                // An unmounted mountpoint (different root inode), whether empty or containing
                // unrelated non-audio entries like .keep, must defer rather than settling
                // ExternalConflict, for both direct owner settlement and worker recovery.
                require(mkdirOne(silentOfflineRoot), "Could not create mountpoint stub");
                const auto keepFilePath = silentOfflineRoot + "/.keep"s;
                const auto noteFilePath = silentOfflineRoot + "/README.txt"s;
                {
                    require(writeAllFile(keepFilePath, "placeholder")
                        && writeAllFile(noteFilePath, "unmounted"),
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
            require(removeFile(silentOfflineRoot + "/.keep"s)
                && removeFile(silentOfflineRoot + "/README.txt"s),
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
                require(rmdirOne(silentOfflineRoot), "Could not remove empty mountpoint stub");

                require(std::ranges::none_of(runtime.notices, [](const std::string &msg) {
                    return msg.contains(std::string_view("\xe2\x80\x94"));
                }), "Silent-offline deferral notice contained an em-dash");

                // Restore the identical library directory and run an available scan with zero
                // ops_file_root_unavailable rows: recovery must wake and settle both automatically.
                require(renamePath(silentOfflineAway, silentOfflineRoot),
                    "Could not restore silent-offline library root directory");
                require(coreSql(profile, generation, "SELECT count(*) FROM ops_file_root_unavailable")[0][0] == std::string("0"),
                    "Expected zero ops_file_root_unavailable rows before restoring scan");
                runtime.scan(silentOfflineRoot);
                require(nt::waitFor([&] {
                    const auto mRow = queryIntent(offMatchIntent);
                    const auto pRow = queryIntent(offPubIntent);
                    return mRow.size() == 1 && mRow[0][0] == std::string("11") && mRow[0][1] == std::string("1")
                        && pRow.size() == 1 && pRow[0][0] == std::string("12") && pRow[0][1] == std::string("1");
                }, 10000), "Available scan on restored root with zero unavailable rows did not settle Matching and Published");
                waitRatingIdle(runtime);
                require(listRatingEditDirs(silentOfflineRoot).empty(),
                    "Restored silent-offline Published journal did not retire side/original");
                require(digest(offMatch) == offMatchDigest && digest(offPub) == offPubDigest,
                    "Restored silent-offline recovery altered file digests on disk");
                {
                    TagLib::FileRef refM((offMatch).c_str(), false);
                    TagLib::FileRef refP((offPub).c_str(), false);
                    require(!refM.isNull() && refM.file()->properties().value("RATING") == TagLib::StringList("85")
                        && !refP.isNull() && refP.file()->properties().value("RATING") == TagLib::StringList("87"),
                        "Restored silent-offline files did not preserve expected RATING tags 85 and 87");
                }
                runtime.stop();
            }
            for (const auto &backup : {ctlMissingBackup, ctlReplacedBackup}) {
                if (!backup.empty()) unlink(backup.c_str());
            }
            for (const auto &side : listRatingEditDirs(accessibleRoot))
                removeRecursively(joinPath(accessibleRoot, side));

            // Positive controls for changed-identity roots: a reorganized root retaining the
            // target's album subdirectory (even with zero audio files left) and a changed root
            // containing another recognized audio file must still finalize ExternalConflict.
            {
                const auto reorgRoot = area + "/reorg-album-conflict"s;
                const auto reorgPrev = area + "/reorg-album-conflict-prev"s;
                const auto reorgAlbum = reorgRoot + "/album-a"s;
                const auto audioPeerRoot = area + "/changed-root-audio-conflict"s;
                const auto audioPeerPrev = area + "/changed-root-audio-conflict-prev"s;
                require(mkpath(reorgAlbum) && mkpath(audioPeerRoot),
                    "Missing changed-root conflict control directories");
                const auto reorgFile = makeRated(reorgAlbum, "solo.flac"s, "Reorg Album Control", "1");
                const auto audioTarget = makeRated(audioPeerRoot, "target.flac"s, "Changed Root Target", "1");
                const auto audioSibling = makeRated(audioPeerRoot, "sibling.flac"s, "Changed Root Sibling", "2");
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
                    const auto stageOne = [&](const std::string &filePath, std::string &backupOut) {
                        const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                            ratingCommand(corePath, filePath, id("edit"), 87)));
                        const auto intentId = outcome.ratingTargets.front().id;
                        const auto attemptId = id("edit");
                        take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptId,
                            d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                        auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot);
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
                    require(renamePath(reorgRoot, reorgPrev) && mkdirOne(reorgRoot)
                        && renamePath(reorgPrev + "/album-a"s, reorgAlbum) && removeFile(reorgFile),
                        "Could not reorganize album-retaining control root");
                    // Replace audioPeerRoot with a new root inode containing only sibling.flac (target.flac missing).
                    require(renamePath(audioPeerRoot, audioPeerPrev) && mkdirOne(audioPeerRoot)
                        && renamePath(audioPeerPrev + "/sibling.flac"s, audioSibling),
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
                    for (const auto &side : listRatingEditDirs(dirPath))
                        removeRecursively(joinPath(dirPath, side));
                }
            }

            // A same-named album directory with a distinct inode under an unmounted volume
            // (containing only non-audio files such as album/README.txt) must defer both direct
            // settlement and worker recovery, then settle cleanly once the original volume returns.
            {
                const auto nestedRoot = area + "/nested-unmounted-root"s;
                const auto nestedAway = area + "/nested-unmounted-root-away"s;
                const auto nestedAlbum = nestedRoot + "/album"s;
                require(mkpath(nestedAlbum), "Could not create nested unmounted-volume root");
                const auto nestedMatch = makeRated(nestedAlbum, "match.flac"s, "Nested Unmounted Match", "1");
                const auto nestedPub = makeRated(nestedAlbum, "pub.flac"s, "Nested Unmounted Pub", "2");
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.scan(nestedRoot);
                    runtime.stop();
                }
                const auto nestedMatchDigest = digest(nestedMatch);
                std::int64_t nestedMatchIntent = 0, nestedPubIntent = 0;
                std::string nestedMatchAttempt, nestedPubAttempt, nestedPubBackupRel;
                std::string nestedPubDigest, nestedPubBackupDigest;
                {
                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    const auto stageNoOp = [&](const std::string &filePath, std::string &attemptOut) {
                        const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                            ratingCommand(corePath, filePath, id("edit"), 85)));
                        const auto intentId = outcome.ratingTargets.front().id;
                        attemptOut = id("edit");
                        take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptOut,
                            d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                        auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptOut, stageRoot);
                        require(stage.has_value(), "Could not prepare nested unmounted no-op mirror");
                        auto pub = scanner::RatingFilePublication::prepare(*stage);
                        require(pub.has_value() && !pub->hasStage(), "Expected no-op manifest for nested unmounted test");
                        take(await<d::CoreResult<void>>([&](auto reply) {
                            take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                        }));
                        return intentId;
                    };
                    const auto stagePublished = [&](const std::string &filePath, std::string &attemptOut, std::string &backupOut) {
                        const auto outcome = take(submit<d::CoreCommandOutcome>(*writer,
                            ratingCommand(corePath, filePath, id("edit"), 87)));
                        const auto intentId = outcome.ratingTargets.front().id;
                        attemptOut = id("edit");
                        take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptOut,
                            d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                        auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptOut, stageRoot);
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
                    nestedPubBackupRel = relativePathOf(nestedRoot, nestedPubBackup);
                    nestedPubDigest = digest(nestedPub);
                    nestedPubBackupDigest = digest(nestedPubBackup);

                    require(renamePath(nestedRoot, nestedAway) && mkpath(nestedAlbum),
                        "Could not swap nested root with distinct-inode album stub");
                    require(writeAllFile(nestedAlbum + "/README.txt"s, "unmounted album placeholder"),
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
                const auto nestedAwayBackup = joinPath(nestedAway, std::string(nestedPubBackupRel));
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    waitRatingIdle(runtime);
                    const auto matchRow = queryIntent(nestedMatchIntent);
                    const auto pubRow = queryIntent(nestedPubIntent);
                    require(matchRow.size() == 1 && matchRow[0][0] == std::string("0") && matchRow[0][1] == std::string("0")
                        && pubRow.size() == 1 && pubRow[0][0] == std::string("0") && pubRow[0][1] == std::string("0"),
                        "Worker recovery settled distinct-inode album/README.txt stub instead of deferring");
                    require(pathExists(nestedAwayBackup) && digest(nestedAwayBackup) == nestedPubBackupDigest,
                        "Deferred nested unmounted recovery disturbed side/original");

                    require(removeRecursively(nestedRoot) && renamePath(nestedAway, nestedRoot),
                        "Could not restore nested root after album/README.txt deferral");
                    runtime.scan(nestedRoot);
                    require(nt::waitFor([&] {
                        const auto mRow = queryIntent(nestedMatchIntent);
                        const auto pRow = queryIntent(nestedPubIntent);
                        return mRow.size() == 1 && mRow[0][0] == std::string("11") && mRow[0][1] == std::string("1")
                            && pRow.size() == 1 && pRow[0][0] == std::string("12") && pRow[0][1] == std::string("1");
                    }, 10000), "Restored nested root scan did not settle Matching and Published");
                    waitRatingIdle(runtime);
                    require(listRatingEditDirs(nestedAlbum).empty(),
                        "Restored nested Published journal did not retire side/original");
                    require(digest(nestedMatch) == nestedMatchDigest && digest(nestedPub) == nestedPubDigest,
                        "Restored nested recovery altered file digests on disk");
                    {
                        TagLib::FileRef refM((nestedMatch).c_str(), false);
                        TagLib::FileRef refP((nestedPub).c_str(), false);
                        require(!refM.isNull() && refM.file()->properties().value("RATING") == TagLib::StringList("85")
                            && !refP.isNull() && refP.file()->properties().value("RATING") == TagLib::StringList("87"),
                            "Restored nested files did not preserve RATING 85 and 87");
                    }
                    runtime.stop();
                }
            }

            // Direct CoreScanStore driver for testing completed scans without worker wakeup and
            // for deterministic concurrent placement version races.
            const auto runDirectCoreScan = [&](d::DomainCoordinator &writer, const std::string &rootDir,
                bool forceFull, const std::function<void()> &onEnumerating = {},
                const std::function<void()> &onPlacementsReady = {}) -> std::string {
                Database cfg("direct-core-scan-" + id("cfg"));
                require(cfg.open(area + "/" + id("cfg") + ".sqlite"),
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

                auto pipeline = std::make_unique<ScanPipeline>(rootDir, 0, std::unordered_map<std::string, TrackFingerprint>{}, options);

                std::string scanFailure;
                std::string incompleteReason;
                bool rootUnavailable = false;
                bool done = false;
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
                const auto run = store.attach(pipeline.get(), ScanStore::Kind::Directory, rootDir, 0, delivery);
                store.failed.connect(ctxTok, [&](std::uint64_t, const std::string &err) {
                    if (scanFailure.empty()) scanFailure = std::string(err);
                });
                pipeline->fingerprintsUnavailable.connect(ctxTok, [&, ownerLoop, ctxTok](const std::string &err) {
                    muzaiten::native::postGuarded(*ownerLoop, ctxTok, [&, err]() {
                        if (scanFailure.empty()) scanFailure = std::string(err);
                    });
                });
                pipeline->enumerationIncomplete.connect(ctxTok,
                    [&, ownerLoop, ctxTok](const std::string &reason, bool unavail) {
                        muzaiten::native::postGuarded(*ownerLoop, ctxTok, [&, reason, unavail]() {
                            incompleteReason = std::string(reason);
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
                                if (!stopped && scanFailure.empty()) {
                                    if (incompleteReason.empty()) availability = ScanRootAvailability::Available;
                                    else if (rootUnavailable) availability = ScanRootAvailability::Unavailable;
                                }
                                store.stampRoot(run, (!scanFailure.empty() ? scanFailure
                                    : stopped ? "Canceled"s : incompleteReason), availability);
                                store.whenCommitted([&] {
                                    done = true;
                                    ownerLoop->wakeup();
                                });
                            });
                        });
                    });
                std::jthread thread([&pipeline]() { pipeline->run(); });
                const auto deadline = Clock::now() + std::chrono::milliseconds(20000);
                while (!done) {
                    const auto now = Clock::now();
                    if (now >= deadline) break;
                    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                    ownerLoop->runOnce(static_cast<int>(std::min<long long>(remaining, 50)));
                }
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
                const auto stagePendingPair = [&](d::DomainCoordinator &writer, const std::string &matchFile,
                    const std::string &pubFile, std::string &matchAttempt, std::string &pubAttempt,
                    std::string &pubBackup) -> std::pair<std::int64_t, std::int64_t> {
                    const auto mOut = take(submit<d::CoreCommandOutcome>(writer,
                        ratingCommand(corePath, matchFile, id("edit"), 85)));
                    const auto mId = mOut.ratingTargets.front().id;
                    matchAttempt = id("edit");
                    take(submit<d::CoreCommandOutcome>(writer, d::CoreCommand{matchAttempt,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, mId, {}}, {}}));
                    auto mStage = scanner::prepareCoreRatingMirror(corePath, mId, matchAttempt, stageRoot);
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
                    auto pStage = scanner::prepareCoreRatingMirror(corePath, pId, pubAttempt, stageRoot);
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
                const auto deepRoot = area + "/deep17-replacement-root"s;
                const auto deepPrev = area + "/deep17-replacement-prev"s;
                require(mkpath(deepRoot), "Could not create depth-17 root");
                const auto deepMatch = makeRated(deepRoot, "target-match.flac"s, "Deep17 Match", "1");
                const auto deepPub = makeRated(deepRoot, "target-pub.flac"s, "Deep17 Pub", "2");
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
                    require(renamePath(deepRoot, deepPrev), "Could not move original depth-17 root");
                    std::string deepNested = deepRoot;
                    for (int level = 1; level <= 17; ++level)
                        deepNested += std::format("/d{:02d}", level);
                    require(mkpath(deepNested), "Could not create depth-17 directory hierarchy");
                    makeRated(deepNested, "sibling.flac"s, "Deep17 Sibling", "3");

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
                        "WHERE r.absolute_path=?1", {deepRoot})[0][0] == std::string("0"),
                        "Available depth-17 scan left ops_file_root_unavailable set");
                    require(nt::waitFor([&] {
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
                const auto wideRoot = area + "/wide1100-replacement-root"s;
                const auto widePrev = area + "/wide1100-replacement-prev"s;
                require(mkpath(wideRoot), "Could not create wide-1100 root");
                const auto wideMatch = makeRated(wideRoot, "target-match.flac"s, "Wide1100 Match", "1");
                const auto widePub = makeRated(wideRoot, "target-pub.flac"s, "Wide1100 Pub", "2");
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
                    require(renamePath(wideRoot, widePrev) && mkdirOne(wideRoot),
                        "Could not replace wide-1100 root");
                    for (int idx = 1; idx <= 1100; ++idx) {
                        require(mkdirOne(wideRoot + std::format("/album-{:04d}", idx)),
                            "Could not create wide-1100 album directory");
                    }
                    std::string lastEnumeratedDir;
                    {
                        DIR *dir = opendir((wideRoot).c_str());
                        require(dir != nullptr, "Could not enumerate wide-1100 replacement root");
                        const auto closeDir = nt::makeScopeGuard([&] { closedir(dir); });
                        while (const dirent *entry = readdir(dir)) {
                            const std::string_view name(entry->d_name);
                            if (name == "." || name == "..") continue;
                            lastEnumeratedDir = std::string(name);
                        }
                    }
                    require(!lastEnumeratedDir.empty(), "Could not identify last enumerated directory in wide-1100 root");
                    makeRated(wideRoot + "/"s + std::string(lastEnumeratedDir),
                        "sibling.flac"s, "Wide1100 Sibling", "3");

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
                    require(walkOnlyErr.empty(), "Direct walk-only native scan of wide-1100 replacement root failed: " + walkOnlyErr);
                    const auto uncapturedMatch = await<d::CoreResult<d::RatingPublicationSettlement>>([&](auto reply) {
                        take(writer->settleRatingPublication(writer->aliveToken(), wideMatchIntent, wideMatchAttempt,
                            d::RatingIntentState::ExternalConflict, true, {}, std::move(reply), false));
                    });
                    require(!uncapturedMatch && uncapturedMatch.error().code == d::CoreErrorCode::StaleRevision,
                        "Walk-only wide-1100 scan confirmed replacement root before capturing any valid audio file");

                    const auto scanErr = runDirectCoreScan(*writer, wideRoot, true);
                    require(scanErr.empty(), "Direct native scan of wide-1100 replacement root failed: " + scanErr);
                    require(coreSql(profile, generation,
                        "SELECT count(*) FROM ops_file_root_unavailable u JOIN ops_file_root r ON r.root=u.root "
                        "WHERE r.absolute_path=?1", {wideRoot})[0][0] == std::string("0"),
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
                    removeRecursively(dirPath);
                }
                removeRecursively(wideRoot);
                removeRecursively(deepRoot);
            }

            // Concurrent placement version advance during a forced directory scan (such as rating
            // recovery settling a pending 87 publication on remount) must revalidate and retry the
            // stale placement batch rather than failing the foreground scan, while obsolete scan
            // epochs must still be rejected.
            {
                const auto raceRoot = area + "/remount-scan-race-root"s;
                require(mkpath(raceRoot), "Could not create remount-scan-race root");
                const auto raceTrack = makeRated(raceRoot, "track.flac"s, "Remount Scan Race", "1");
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
                    auto stage = scanner::prepareCoreRatingMirror(corePath, raceIntent, raceAttempt, stageRoot);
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
                        raceRoot, "track.flac", *observed, publishedTrack,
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
                    require(scanErr.empty(),
                        "Forced scan failed on concurrent placement version advance: " + scanErr);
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
                        {raceRoot})[0][0];
                    require(failureCount == std::string("0"),
                        "Retried forced scan left ops_file_failure rows");

                    // Negative control: an obsolete scan epoch must still be rejected without retrying.
                    const auto obsoleteErr = runDirectCoreScan(*writer, raceRoot, true, [&] {
                        take(submit<d::CoreCommandOutcome>(*writer,
                            d::CoreCommand{id("scan"), d::BeginFileScan{raceRoot}, {}}));
                    });
                    require(obsoleteErr == "File scan is obsolete"s,
                        "Obsolete scan epoch was not rejected: " + obsoleteErr);
                }

                // Repeated runtime startup remount-rescan trials alongside pending 87 recovery.
                for (int trial = 0; trial < 4; ++trial) {
                    const auto trialRoot = area + "/remount-trial-" + std::to_string(trial);
                    const auto trialAway = area + "/remount-trial-" + std::to_string(trial) + "-away";
                    require(mkpath(trialRoot), "Could not create remount trial root");
                    const auto trialTrack = makeRated(trialRoot, "track.flac"s, "Remount Trial", "1");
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
                        auto stage = scanner::prepareCoreRatingMirror(corePath, trialIntent, attempt, stageRoot);
                        require(stage.has_value(), "Could not prepare remount trial mirror");
                        auto pub = scanner::RatingFilePublication::prepare(*stage);
                        require(pub.has_value() && pub->hasStage(), "Expected staged manifest for remount trial");
                        take(await<d::CoreResult<void>>([&](auto reply) {
                            take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                        }));
                        require(pub->publish() == scanner::RatingFilePublication::State::Published,
                            "Could not publish remount trial fixture");
                        require(renamePath(trialRoot, trialAway) && mkdirOne(trialRoot),
                            "Could not swap remount trial stub");
                        require(writeAllFile(trialRoot + "/.keep"s, "stub"),
                            "Could not write .keep stub for remount trial");
                    }
                    require(removeRecursively(trialRoot) && renamePath(trialAway, trialRoot),
                        "Could not restore remount trial root");
                    {
                        ScanRuntime runtime(profile, generation);
                        runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                        const auto scanOutcome = runtime.scan(trialRoot, true);
                        require(scanOutcome.error.empty(),
                            "Forced scan on remount trial failed: " + scanOutcome.error);
                        require(nt::waitFor([&] {
                            const auto row = queryIntent(trialIntent);
                            return row.size() == 1 && row[0][0] == std::string("12") && row[0][1] == std::string("1");
                        }, 10000), "Remount trial did not settle Published (12, 1)");
                        waitRatingIdle(runtime);
                        runtime.stop();
                    }
                }
            }

            const auto execCoreSql = [&](const std::string &sql, const std::vector<std::string> &binds = {}) {
                const auto dbPath = joinPath(std::string(profile.profile().data), 
                    "generations/"s + std::string(generation.text()) + "/core.sqlite"s);
                sqlite3 *raw = nullptr;
                require(sqlite3_open_v2((dbPath).c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK,
                    "Cannot open Core SQLite for fixture state update");
                const auto closeRaw = nt::makeScopeGuard([&] { sqlite3_close(raw); });
                sqlite3_stmt *stmt = nullptr;
                require(sqlite3_prepare_v2(raw, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK, sqlite3_errmsg(raw));
                const auto fin = nt::makeScopeGuard([&] { sqlite3_finalize(stmt); });
                for (std::size_t idx = 0; idx < binds.size(); ++idx) {
                    require(sqlite3_bind_text(stmt, static_cast<int>(idx + 1), binds[idx].data(),
                        static_cast<int>(binds[idx].size()), SQLITE_TRANSIENT) == SQLITE_OK, sqlite3_errmsg(raw));
                }
                require(sqlite3_step(stmt) == SQLITE_DONE, sqlite3_errmsg(raw));
            };

            // A failed sibling capture retained from an earlier root identity must not confirm
            // that earlier offline root when exposed again with only non-audio placeholders.
            {
                const auto fsRoot = area + "/failed-sibling-root"s;
                const auto fsRootA = area + "/failed-sibling-root-a"s;
                const auto fsRootB = area + "/failed-sibling-root-b"s;
                require(mkpath(fsRoot), "Could not create failed-sibling root A");
                makeRated(fsRoot, "sibling.flac"s, "Failed Sibling A", "1");
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.scan(fsRoot);
                    runtime.stop();
                }
                struct stat rootAStat {};
                require(lstat((fsRoot).c_str(), &rootAStat) == 0,
                    "Could not stat failed-sibling root A");

                // Replace A with B containing valid album tracks and an unreadable sibling.flac.
                require(renamePath(fsRoot, fsRootA) && mkpath(fsRoot + "/album"s),
                    "Could not create failed-sibling root B");
                const auto fsMatch = makeRated(fsRoot + "/album"s, "match.flac"s, "Failed Sibling Match", "1");
                const auto fsPub = makeRated(fsRoot + "/album"s, "pub.flac"s, "Failed Sibling Pub", "2");
                {
                    require(writeAllFile(fsRoot + "/sibling.flac"s, "corrupt non-audio sibling payload"),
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
                    "WHERE r.absolute_path=?1 AND p.relative_path='sibling.flac'", {fsRoot});
                require(sibRows.size() == 1 && sibRows[0][0] == std::string("1")
                    && sibRows[0][1] != sibRows[0][2]
                    && sibRows[0][3] == std::to_string(rootAStat.st_ino)
                    && sibRows[0][4] == std::string("1"),
                    "Failed sibling did not retain stale root A capture behind a current read failure");

                const auto fsMatchDigest = digest(fsMatch);
                std::int64_t fsMatchIntent = 0, fsPubIntent = 0;
                std::string fsMatchAttempt, fsPubAttempt, fsPubBackupRel;
                std::string fsPubDigest, fsPubBackupDigest;
                {
                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    const auto mOut = take(submit<d::CoreCommandOutcome>(*writer,
                        ratingCommand(corePath, fsMatch, id("edit"), 85)));
                    fsMatchIntent = mOut.ratingTargets.front().id;
                    fsMatchAttempt = id("edit");
                    take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{fsMatchAttempt,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, fsMatchIntent, {}}, {}}));
                    auto mStage = scanner::prepareCoreRatingMirror(corePath, fsMatchIntent, fsMatchAttempt, stageRoot);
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
                    auto pStage = scanner::prepareCoreRatingMirror(corePath, fsPubIntent, fsPubAttempt, stageRoot);
                    require(pStage.has_value(), "Could not prepare failed-sibling 87 mirror");
                    auto pPub = scanner::RatingFilePublication::prepare(*pStage);
                    require(pPub.has_value() && pPub->hasStage(), "Expected staged manifest for failed-sibling 87");
                    const auto pubBackup = pPub->originalBackupPath();
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer->recordRatingJournal(writer->aliveToken(), pStage->claim(), pPub->manifest(), std::move(reply)));
                    }));
                    require(pPub->publish() == scanner::RatingFilePublication::State::Published,
                        "Could not publish failed-sibling 87 fixture");
                    fsPubBackupRel = relativePathOf(fsRoot, pubBackup);
                    fsPubDigest = digest(fsPub);
                    fsPubBackupDigest = digest(pubBackup);

                    // Expose original root A again (keeping A's exact inode) with only album/README.txt.
                    require(removeFile(fsRootA + "/sibling.flac"s) && mkpath(fsRootA + "/album"s),
                        "Could not prepare root A placeholder contents");
                    require(writeAllFile(fsRootA + "/album/README.txt"s, "offline root A placeholder"),
                        "Could not write album/README.txt on root A");
                    require(renamePath(fsRoot, fsRootB) && renamePath(fsRootA, fsRoot),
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
                const auto fsAwayBackup = joinPath(fsRootB, std::string(fsPubBackupRel));
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    waitRatingIdle(runtime);
                    const auto mRow = queryIntent(fsMatchIntent);
                    const auto pRow = queryIntent(fsPubIntent);
                    require(mRow.size() == 1 && mRow[0][0] == std::string("0") && mRow[0][1] == std::string("0")
                        && pRow.size() == 1 && pRow[0][0] == std::string("0") && pRow[0][1] == std::string("0"),
                        "Worker recovery finalized ExternalConflict via failed sibling capture on offline root A");
                    require(pathExists(fsAwayBackup) && digest(fsAwayBackup) == fsPubBackupDigest,
                        "Deferred failed-sibling recovery disturbed side/original");
                    runtime.stop();
                }
                // Even without ops_binding_root, the sibling fallback must exclude failed sibling captures.
                execCoreSql(
                    "DELETE FROM ops_binding_root WHERE root=(SELECT root FROM ops_file_root WHERE absolute_path=?1)",
                    {fsRoot});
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
                require(removeRecursively(fsRoot) && renamePath(fsRootB, fsRoot),
                    "Could not restore failed-sibling root B");
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    runtime.scan(fsRoot);
                    require(nt::waitFor([&] {
                        const auto mRow = queryIntent(fsMatchIntent);
                        const auto pRow = queryIntent(fsPubIntent);
                        return mRow.size() == 1 && mRow[0][0] == std::string("11") && mRow[0][1] == std::string("1")
                            && pRow.size() == 1 && pRow[0][0] == std::string("12") && pRow[0][1] == std::string("1");
                    }, 10000), "Restored failed-sibling root B did not settle Matching and Published");
                    waitRatingIdle(runtime);
                    require(listRatingEditDirs(fsRoot + "/album"s).empty(),
                        "Restored failed-sibling root B did not retire side/original");
                    require(digest(fsMatch) == fsMatchDigest && digest(fsPub) == fsPubDigest,
                        "Restored failed-sibling root B altered file digests");
                    runtime.stop();
                }
                removeRecursively(fsRoot);
            }

            // A file exceeding the 32 MiB local-binding content budget must still record its scan
            // root identity independently of whole-file hashing, and even when expected root
            // identity is absent after an incomplete scan, a same-device nested placeholder must
            // defer rather than finalizing ExternalConflict.
            {
                const auto largeRoot = area + "/large-overbudget-root"s;
                const auto largeAway = area + "/large-overbudget-away"s;
                const auto largeAlbum = largeRoot + "/album"s;
                const auto largeUnreadable = largeRoot + "/unreadable"s;
                const auto cleanLarge = nt::makeScopeGuard([&] {
                    chmod((largeUnreadable).c_str(), 0755);
                    chmod((largeAway + "/unreadable"s).c_str(), 0755);
                    removeRecursively(largeRoot);
                    removeRecursively(largeAway);
                });
                require(mkpath(largeAlbum), "Could not create large-FLAC root");
                const auto largeMatch = makeRated(largeAlbum, "large-match.flac"s, "Large Match", "1");
                const auto largePub = makeRated(largeAlbum, "large-pub.flac"s, "Large Pub", "2");
                constexpr std::int64_t largeBytes = 35138700;
                for (const auto &largePath : {largeMatch, largePub}) {
                    require(::truncate(largePath.c_str(), largeBytes) == 0,
                        "Could not resize large FLAC fixture past 32 MiB budget");
                }
                struct stat largeRootStat {};
                require(lstat((largeRoot).c_str(), &largeRootStat) == 0,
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
                    {largeRoot});
                require(largeProofRows.size() == 2 && std::ranges::all_of(largeProofRows, [&](const auto &row) {
                    return !row[0].has_value()
                        && row[1] == std::to_string(largeRootStat.st_dev)
                        && row[2] == std::to_string(largeRootStat.st_ino);
                }), "Over-budget >32 MiB FLAC capture did not record root identity independently of content digest");

                // Run a forced scan with one unrelated unreadable subdirectory so succeeded=0,
                // ops_binding_root is removed, and ops_file_root_unavailable remains empty.
                require(mkpath(largeUnreadable)
                    && chmod((largeUnreadable).c_str(), 0000) == 0,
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
                    "WHERE r.absolute_path=?1", {largeRoot});
                require(largeScanRows.size() == 1 && largeScanRows[0][0] == std::string("0")
                    && largeScanRows[0][1] == std::string("0") && largeScanRows[0][2] == std::string("0"),
                    "Incomplete forced scan did not clear ops_binding_root with zero unavailable markers");

                const auto largeMatchDigest = digest(largeMatch);
                std::int64_t largeMatchIntent = 0, largePubIntent = 0;
                std::string largeMatchAttempt, largePubAttempt, largePubBackupRel;
                std::string largePubDigest, largePubBackupDigest;
                {
                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    const auto mOut = take(submit<d::CoreCommandOutcome>(*writer,
                        ratingCommand(corePath, largeMatch, id("edit"), 85)));
                    largeMatchIntent = mOut.ratingTargets.front().id;
                    largeMatchAttempt = id("edit");
                    take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{largeMatchAttempt,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, largeMatchIntent, {}}, {}}));
                    auto mStage = scanner::prepareCoreRatingMirror(corePath, largeMatchIntent, largeMatchAttempt, stageRoot);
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
                    auto pStage = scanner::prepareCoreRatingMirror(corePath, largePubIntent, largePubAttempt, stageRoot);
                    require(pStage.has_value(), "Could not prepare large-FLAC 87 mirror");
                    auto pPub = scanner::RatingFilePublication::prepare(*pStage);
                    require(pPub.has_value() && pPub->hasStage(), "Expected staged manifest for large-FLAC 87");
                    const auto pubBackup = pPub->originalBackupPath();
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer->recordRatingJournal(writer->aliveToken(), pStage->claim(), pPub->manifest(), std::move(reply)));
                    }));
                    require(pPub->publish() == scanner::RatingFilePublication::State::Published,
                        "Could not publish large-FLAC 87 fixture");
                    largePubBackupRel = relativePathOf(largeRoot, pubBackup);
                    largePubDigest = digest(largePub);
                    largePubBackupDigest = digest(pubBackup);

                    // Substitute a same-device directory containing only album/README.txt.
                    require(renamePath(largeRoot, largeAway) && mkpath(largeAlbum),
                        "Could not swap large-FLAC root with same-device stub");
                    require(writeAllFile(largeAlbum + "/README.txt"s, "same-device stub"),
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
                    {largeRoot});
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
                    require(lstat((largeAlbum).c_str(), &stubAlbumStat) == 0
                        && lstat((largeAway + "/album"s).c_str(), &awayAlbumStat) == 0,
                        "Could not stat albums for direct scanRootReachable check");
                    d::RatingPublicationProof probe;
                    probe.sourcePath = largeMatch;
                    probe.parentDevice = static_cast<std::uint64_t>(awayAlbumStat.st_dev);
                    probe.parentInode = static_cast<std::uint64_t>(awayAlbumStat.st_ino);
                    require(!probe.scanRootReachable(largeRoot, {}, {}, {}),
                        "scanRootReachable accepted bare same-device match for nested path without root identity");
                    // With a synthetic differing parentDevice below an unchanged root identity,
                    // scanRootReachable must reject an unmounted mountpoint on the root device.
                    probe.parentDevice = static_cast<std::uint64_t>(stubAlbumStat.st_dev) + 1;
                    struct stat stubRootStat {};
                    require(lstat((largeRoot).c_str(), &stubRootStat) == 0,
                        "Could not stat stub root for nested-device unit check");
                    require(!probe.scanRootReachable(largeRoot,
                        std::to_string(stubRootStat.st_dev), std::to_string(stubRootStat.st_ino), {}),
                        "scanRootReachable bypassed nested parent device beneath an unchanged scan root");
                }

                // Restore intact large root (still with NULL root_device/root_inode on the legacy rows)
                // and verify both journals settle cleanly and retire side/original.
                require(chmod((largeAway + "/unreadable"s).c_str(), 0755) == 0
                    && removeRecursively(largeAway + "/unreadable"s)
                    && removeRecursively(largeRoot) && renamePath(largeAway, largeRoot),
                    "Could not restore large-FLAC root");
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    runtime.scan(largeRoot);
                    require(nt::waitFor([&] {
                        const auto mRow = queryIntent(largeMatchIntent);
                        const auto pRow = queryIntent(largePubIntent);
                        return mRow.size() == 1 && mRow[0][0] == std::string("11") && mRow[0][1] == std::string("1")
                            && pRow.size() == 1 && pRow[0][0] == std::string("12") && pRow[0][1] == std::string("1");
                    }, 10000), "Restored large-FLAC root did not settle Matching and Published");
                    waitRatingIdle(runtime);
                    require(listRatingEditDirs(largeAlbum).empty(),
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
                const auto nestedMountArea = area + "/nested-mount-subproc"s;
                require(mkpath(nestedMountArea), "Could not create nested-mount regression scratch directory");
                const auto unshareProc = nt::runProcess("unshare", {"-Ur", "-m",
                    selfExePath(), "--nested-mount-regression", nestedMountArea}, 60000);
                require(!unshareProc.timedOut,
                    "Nested mount regression child process timed out");
                require(unshareProc.ok(),
                    "Nested mount regression failed: "
                        + unshareProc.stderrData + unshareProc.stdoutData);
                removeRecursively(nestedMountArea);
            }

            // A stale placement retry paused at filePlacementsReady must bind its observations to
            // the walk's enumerated root identity and abort without publishing placement losses or
            // an available walk receipt if the root directory is replaced before commit.
            {
                const auto stageRacePublished = [&](d::DomainCoordinator &writer, const std::string &rootDir,
                    const std::string &filePath, std::string &attemptOut,
                    std::shared_ptr<const d::RatingPublicationRead> &readOut,
                    std::unique_ptr<scanner::RatingFilePublication> &pubOut) -> std::int64_t {
                    const auto outcome = take(submit<d::CoreCommandOutcome>(writer,
                        ratingCommand(corePath, filePath, id("edit"), 87)));
                    const auto intentId = outcome.ratingTargets.front().id;
                    attemptOut = id("edit");
                    take(submit<d::CoreCommandOutcome>(writer, d::CoreCommand{attemptOut,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                    auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptOut, stageRoot);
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
                        rootDir, "track.flac", *observed, publishedTrack,
                        rawToHex(pub->outputDigest()));
                    require(proofContent != nullptr, "Could not build content proof for placement-retry test");
                    readOut = std::make_shared<d::RatingPublicationRead>(
                        d::RatingPublicationRead{*observed, muzaiten::scanner::fileTagCaptureFromTrack(publishedTrack),
                            proofContent});
                    pubOut = std::make_unique<scanner::RatingFilePublication>(std::move(*pub));
                    return intentId;
                };

                // Case A: Swap root away to an empty replacement directory while paused at filePlacementsReady.
                const auto swapRoot = area + "/retry-swap-root"s;
                const auto swapAway = area + "/retry-swap-away"s;
                require(mkpath(swapRoot), "Could not create retry-swap root");
                const auto swapTrack = makeRated(swapRoot, "track.flac"s, "Retry Swap Track", "1");
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.scan(swapRoot);
                    runtime.stop();
                }
                struct stat swapOrigStat {};
                require(lstat((swapRoot).c_str(), &swapOrigStat) == 0,
                    "Could not stat retry-swap original root");
                std::string swapPublishedDigest;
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
                        require(renamePath(swapRoot, swapAway) && mkdirOne(swapRoot),
                            "Could not swap root to empty replacement directory at filePlacementsReady");
                    });
                    require(!swapErr.empty(),
                        "Scan succeeded despite root replacement while paused at filePlacementsReady");

                    const auto placementRow = coreSql(profile, generation,
                        "SELECT p.version, p.present FROM ops_file_placement p "
                        "JOIN ops_file_root r ON r.root=p.root WHERE r.absolute_path=?1 AND p.relative_path='track.flac'",
                        {swapRoot});
                    require(placementRow.size() == 1 && placementRow[0][0] == std::string("4")
                        && placementRow[0][1] == std::string("1"),
                        "Stale placement retry marked intact track missing after root replacement");
                    const auto walkRows = coreSql(profile, generation,
                        "SELECT sr.succeeded, EXISTS(SELECT 1 FROM ops_binding_root br WHERE br.root=r.root) "
                        "FROM ops_file_root r JOIN ops_file_scan_result sr ON sr.root=r.root "
                        "WHERE r.absolute_path=?1", {swapRoot});
                    require(walkRows.size() == 1 && walkRows[0][0] == std::string("0")
                        && walkRows[0][1] == std::string("0"),
                        "Replaced root scan recorded succeeded=1 or retained stale ops_binding_root");
                }
                require(removeRecursively(swapRoot) && renamePath(swapAway, swapRoot),
                    "Could not restore retry-swap original root");
                require(digest(swapTrack) == swapPublishedDigest,
                    "Restored retry-swap root lost intact published file");
                removeRecursively(swapRoot);

                // Case B: Identical pause at filePlacementsReady with the original root directory retained.
                const auto keepRoot = area + "/retry-keep-root"s;
                require(mkpath(keepRoot), "Could not create retry-keep root");
                const auto keepTrack = makeRated(keepRoot, "track.flac"s, "Retry Keep Track", "1");
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.scan(keepRoot);
                    runtime.stop();
                }
                struct stat keepOrigStat {};
                require(lstat((keepRoot).c_str(), &keepOrigStat) == 0,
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
                    require(keepErr.empty(),
                        "Retained-root stale placement retry failed: " + keepErr);
                    const auto placementRow = coreSql(profile, generation,
                        "SELECT p.version, p.present FROM ops_file_placement p "
                        "JOIN ops_file_root r ON r.root=p.root WHERE r.absolute_path=?1 AND p.relative_path='track.flac'",
                        {keepRoot});
                    require(placementRow.size() == 1 && placementRow[0][0] == std::string("6")
                        && placementRow[0][1] == std::string("1"),
                        "Retained-root stale placement retry did not finish at version 6, present=1");
                    const auto walkRows = coreSql(profile, generation,
                        "SELECT sr.succeeded, br.inode FROM ops_file_root r "
                        "JOIN ops_file_scan_result sr ON sr.root=r.root "
                        "JOIN ops_binding_root br ON br.root=r.root WHERE r.absolute_path=?1",
                        {keepRoot});
                    require(walkRows.size() == 1 && walkRows[0][0] == std::string("1")
                        && walkRows[0][1] == std::to_string(keepOrigStat.st_ino),
                        "Retained-root stale placement retry did not record available walk for original root inode");
                }
                removeRecursively(keepRoot);

                // Case C: Root replacement between UpdateFilePlacements submission and Core owner
                // execution must roll back sightings, losses, mid-transaction swaps, and retries.
                const auto clearPlacementHooks = nt::makeScopeGuard([&] {
                    std::lock_guard lock(placementHookMutex);
                    onPlacementRootSelect = {};
                    onPlacementRowWrite = {};
                    placementRootSelectSkip = 0;
                    placementRowWriteSkip = 0;
                });

                // Subcase C1: Restore root B right before Core owner executes the second
                // UpdateFilePlacements batch (missing-file loss for track.flac).
                {
                    const auto lossRoot = area + "/queued-loss-root"s;
                    const auto lossAwayB = area + "/queued-loss-away-b"s;
                    const auto lossAwayA = area + "/queued-loss-away-a"s;
                    const auto cleanLoss = nt::makeScopeGuard([&] {
                        removeRecursively(lossRoot);
                        removeRecursively(lossAwayB);
                        removeRecursively(lossAwayA);
                    });
                    require(mkpath(lossRoot), "Could not create queued-loss root B");
                    const auto trackB = makeRated(lossRoot, "track.flac"s, "Queued Loss Original", "1");
                    {
                        ScanRuntime runtime(profile, generation);
                        runtime.scan(lossRoot);
                        runtime.stop();
                    }
                    const auto preRow = coreSql(profile, generation,
                        "SELECT p.version, p.present FROM ops_file_placement p "
                        "JOIN ops_file_root r ON r.root=p.root WHERE r.absolute_path=?1 AND p.relative_path='track.flac'",
                        {lossRoot});
                    require(preRow.size() == 1 && preRow[0][0] == std::string("2") && preRow[0][1] == std::string("1"),
                        "Expected queued-loss track.flac at version 2, present 1 before forced scan");
                    const auto trackBDigest = digest(trackB);

                    require(renamePath(lossRoot, lossAwayB) && mkpath(lossRoot),
                        "Could not swap root B aside for directory A");
                    makeRated(lossRoot, "other.flac"s, "Queued Loss Directory A", "2");

                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    bool swapped = false;
                    {
                        std::lock_guard lock(placementHookMutex);
                        // Skip batch 1's entry select and beforeCommit select so we fire on batch 2 entry (loss batch).
                        placementRootSelectSkip = 2;
                        onPlacementRootSelect = [&] {
                            require(renamePath(lossRoot, lossAwayA) && renamePath(lossAwayB, lossRoot),
                                "Could not restore root B before loss batch execution");
                            swapped = true;
                        };
                    }
                    const auto scanErr = runDirectCoreScan(*writer, lossRoot, true);
                    require(swapped && scanErr == "Source directory changed during enumeration"s,
                        "Queued loss batch did not abort when root B was restored before owner execution: "
                            + scanErr);

                    const auto postRow = coreSql(profile, generation,
                        "SELECT p.version, p.present FROM ops_file_placement p "
                        "JOIN ops_file_root r ON r.root=p.root WHERE r.absolute_path=?1 AND p.relative_path='track.flac'",
                        {lossRoot});
                    require(postRow.size() == 1 && postRow[0][0] == std::string("2") && postRow[0][1] == std::string("1"),
                        "Queued loss batch committed disappearance after root B was restored");
                    const auto lossCount = coreSql(profile, generation,
                        "SELECT count(*) FROM ops_binding_loss l JOIN ops_file_placement p ON p.file_rid=l.file_rid "
                        "JOIN ops_file_root r ON r.root=p.root WHERE r.absolute_path=?1",
                        {lossRoot})[0][0];
                    require(lossCount == std::string("0"),
                        "Queued loss batch recorded ops_binding_loss after root B was restored");
                    const auto walkRow = coreSql(profile, generation,
                        "SELECT sr.succeeded, EXISTS(SELECT 1 FROM ops_binding_root br WHERE br.root=r.root) "
                        "FROM ops_file_root r JOIN ops_file_scan_result sr ON sr.root=r.root "
                        "WHERE r.absolute_path=?1", {lossRoot});
                    require(walkRow.size() == 1 && walkRow[0][0] == std::string("0") && walkRow[0][1] == std::string("0"),
                        "Queued loss swap scan recorded succeeded=1 or retained ops_binding_root");
                    require(digest(trackB) == trackBDigest, "Queued loss swap disturbed original track.flac");
                }

                // Subcase C2: Restore root B right before Core owner executes the first
                // UpdateFilePlacements batch (sighting of other.flac).
                {
                    const auto sightRoot = area + "/queued-sighting-root"s;
                    const auto sightAwayB = area + "/queued-sighting-away-b"s;
                    const auto sightAwayA = area + "/queued-sighting-away-a"s;
                    const auto cleanSight = nt::makeScopeGuard([&] {
                        removeRecursively(sightRoot);
                        removeRecursively(sightAwayB);
                        removeRecursively(sightAwayA);
                    });
                    require(mkpath(sightRoot), "Could not create queued-sighting root B");
                    const auto trackB = makeRated(sightRoot, "track.flac"s, "Queued Sighting Original", "1");
                    {
                        ScanRuntime runtime(profile, generation);
                        runtime.scan(sightRoot);
                        runtime.stop();
                    }
                    const auto trackBDigest = digest(trackB);
                    require(renamePath(sightRoot, sightAwayB) && mkpath(sightRoot),
                        "Could not swap sighting root B aside for directory A");
                    makeRated(sightRoot, "other.flac"s, "Queued Sighting Directory A", "2");

                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    bool swapped = false;
                    {
                        std::lock_guard lock(placementHookMutex);
                        placementRootSelectSkip = 0;
                        onPlacementRootSelect = [&] {
                            require(renamePath(sightRoot, sightAwayA) && renamePath(sightAwayB, sightRoot),
                                "Could not restore root B before sighting batch execution");
                            swapped = true;
                        };
                    }
                    const auto scanErr = runDirectCoreScan(*writer, sightRoot, true);
                    require(swapped && scanErr == "Source directory changed during enumeration"s,
                        "Queued sighting batch did not abort when root B was restored before owner execution: "
                            + scanErr);

                    const auto phantomCount = coreSql(profile, generation,
                        "SELECT count(*) FROM ops_file_placement p JOIN ops_file_root r ON r.root=p.root "
                        "WHERE r.absolute_path=?1 AND p.relative_path='other.flac'",
                        {sightRoot})[0][0];
                    require(phantomCount == std::string("0"),
                        "Queued sighting batch admitted phantom other.flac after root B was restored");
                    const auto trackRow = coreSql(profile, generation,
                        "SELECT p.version, p.present FROM ops_file_placement p JOIN ops_file_root r ON r.root=p.root "
                        "WHERE r.absolute_path=?1 AND p.relative_path='track.flac'",
                        {sightRoot});
                    require(trackRow.size() == 1 && trackRow[0][0] == std::string("2") && trackRow[0][1] == std::string("1"),
                        "Queued sighting abort altered intact track.flac placement");
                    require(digest(trackB) == trackBDigest, "Queued sighting abort disturbed track.flac");
                }

                // Subcase C3: Restore root B mid-transaction after UPDATE ops_file_placement and
                // before beforeCommit so the durable boundary rolls back the placement loss.
                {
                    const auto midRoot = area + "/queued-midtx-root"s;
                    const auto midAwayB = area + "/queued-midtx-away-b"s;
                    const auto midAwayA = area + "/queued-midtx-away-a"s;
                    const auto cleanMid = nt::makeScopeGuard([&] {
                        removeRecursively(midRoot);
                        removeRecursively(midAwayB);
                        removeRecursively(midAwayA);
                    });
                    require(mkpath(midRoot), "Could not create mid-transaction root B");
                    const auto trackB = makeRated(midRoot, "track.flac"s, "MidTx Original", "1");
                    {
                        ScanRuntime runtime(profile, generation);
                        runtime.scan(midRoot);
                        runtime.stop();
                    }
                    require(renamePath(midRoot, midAwayB) && mkpath(midRoot),
                        "Could not swap mid-tx root B aside for directory A");
                    makeRated(midRoot, "other.flac"s, "MidTx Directory A", "2");

                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    bool swapped = false;
                    {
                        std::lock_guard lock(placementHookMutex);
                        // Skip batch 1's INSERT of other.flac so the hook fires on batch 2's UPDATE of track.flac.
                        placementRowWriteSkip = 1;
                        onPlacementRowWrite = [&] {
                            require(renamePath(midRoot, midAwayA) && renamePath(midAwayB, midRoot),
                                "Could not restore root B mid-transaction before commit");
                            swapped = true;
                        };
                    }
                    const auto scanErr = runDirectCoreScan(*writer, midRoot, true);
                    require(swapped && scanErr == "Source directory changed during enumeration"s,
                        "Mid-transaction root swap did not roll back at beforeCommit: " + scanErr);
                    const auto postRow = coreSql(profile, generation,
                        "SELECT p.version, p.present FROM ops_file_placement p JOIN ops_file_root r ON r.root=p.root "
                        "WHERE r.absolute_path=?1 AND p.relative_path='track.flac'",
                        {midRoot});
                    require(postRow.size() == 1 && postRow[0][0] == std::string("2") && postRow[0][1] == std::string("1"),
                        "Mid-transaction root swap committed placement loss instead of rolling back");
                    const auto lossCount = coreSql(profile, generation,
                        "SELECT count(*) FROM ops_binding_loss l JOIN ops_file_placement p ON p.file_rid=l.file_rid "
                        "JOIN ops_file_root r ON r.root=p.root WHERE r.absolute_path=?1",
                        {midRoot})[0][0];
                    require(lossCount == std::string("0"),
                        "Mid-transaction root swap leaked ops_binding_loss after rollback");
                }

                // Subcase C4: Swap root between a StaleRevision retry submission and Core owner
                // execution; the retry must be rejected and rolled back cleanly.
                {
                    const auto retrySwapRoot = area + "/queued-retry-swap-root"s;
                    const auto retrySwapAway = area + "/queued-retry-swap-away"s;
                    const auto cleanRetrySwap = nt::makeScopeGuard([&] {
                        removeRecursively(retrySwapRoot);
                        removeRecursively(retrySwapAway);
                    });
                    require(mkpath(retrySwapRoot), "Could not create queued-retry-swap root");
                    const auto retryTrack = makeRated(retrySwapRoot, "track.flac"s, "Queued Retry Swap", "1");
                    {
                        ScanRuntime runtime(profile, generation);
                        runtime.scan(retrySwapRoot);
                        runtime.stop();
                    }
                    std::string publishedDigest;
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
                                require(renamePath(retrySwapRoot, retrySwapAway) && mkdirOne(retrySwapRoot),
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
                        require(swappedBeforeRetry && retryErr == "Source directory changed during enumeration"s,
                            "Queued StaleRevision retry did not reject root replacement at Core owner: "
                                + retryErr);
                        const auto placementRow = coreSql(profile, generation,
                            "SELECT p.version, p.present FROM ops_file_placement p "
                            "JOIN ops_file_root r ON r.root=p.root WHERE r.absolute_path=?1 AND p.relative_path='track.flac'",
                            {retrySwapRoot});
                        require(placementRow.size() == 1 && placementRow[0][0] == std::string("4")
                            && placementRow[0][1] == std::string("1"),
                            "Queued StaleRevision retry modified placement after root replacement");
                        const auto walkRow = coreSql(profile, generation,
                            "SELECT sr.succeeded, EXISTS(SELECT 1 FROM ops_binding_root br WHERE br.root=r.root) "
                            "FROM ops_file_root r JOIN ops_file_scan_result sr ON sr.root=r.root "
                            "WHERE r.absolute_path=?1", {retrySwapRoot});
                        require(walkRow.size() == 1 && walkRow[0][0] == std::string("0")
                            && walkRow[0][1] == std::string("0"),
                            "Queued StaleRevision retry recorded succeeded=1 or retained ops_binding_root");
                    }
                    require(removeRecursively(retrySwapRoot) && renamePath(retrySwapAway, retrySwapRoot),
                        "Could not restore queued-retry-swap original root");
                    require(digest(retryTrack) == publishedDigest,
                        "Restored queued-retry-swap root lost intact published file");
                }
            }

            // An unscanned substitute root containing only a 0-byte or corrupt non-audio file with
            // an audio suffix must never confirm reachability or finalize ExternalConflict, while
            // restoring the original root settles both 85 and 87 cleanly.
            {
                const auto stubRoot = area + "/unreadable-audio-stub-root"s;
                const auto stubAway = area + "/unreadable-audio-stub-away"s;
                const auto stubAlbum = stubRoot + "/album"s;
                const auto cleanStub = nt::makeScopeGuard([&] {
                    removeRecursively(stubRoot);
                    removeRecursively(stubAway);
                });
                require(mkpath(stubAlbum), "Could not create unreadable-audio-stub root");
                const auto stubMatch = makeRated(stubAlbum, "rated-match.flac"s, "Stub Audio Match", "1");
                const auto stubPub = makeRated(stubAlbum, "rated-pub.flac"s, "Stub Audio Pub", "2");
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.scan(stubRoot);
                    runtime.stop();
                }
                const auto stubMatchDigest = digest(stubMatch);
                std::int64_t stubMatchIntent = 0, stubPubIntent = 0;
                std::string stubMatchAttempt, stubPubAttempt, stubPubBackupRel;
                std::string stubPubDigest, stubPubBackupDigest;
                {
                    auto writer = open(path, d::DomainOpen::ExistingPair);
                    const auto mOut = take(submit<d::CoreCommandOutcome>(*writer,
                        ratingCommand(corePath, stubMatch, id("edit"), 85)));
                    stubMatchIntent = mOut.ratingTargets.front().id;
                    stubMatchAttempt = id("edit");
                    take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{stubMatchAttempt,
                        d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, stubMatchIntent, {}}, {}}));
                    auto mStage = scanner::prepareCoreRatingMirror(corePath, stubMatchIntent, stubMatchAttempt, stageRoot);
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
                    auto pStage = scanner::prepareCoreRatingMirror(corePath, stubPubIntent, stubPubAttempt, stageRoot);
                    require(pStage.has_value(), "Could not prepare unreadable-audio-stub 87 mirror");
                    auto pPub = scanner::RatingFilePublication::prepare(*pStage);
                    require(pPub.has_value() && pPub->hasStage(), "Expected staged manifest for unreadable-audio-stub 87");
                    const auto backupPath = pPub->originalBackupPath();
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer->recordRatingJournal(writer->aliveToken(), pStage->claim(), pPub->manifest(), std::move(reply)));
                    }));
                    require(pPub->publish() == scanner::RatingFilePublication::State::Published,
                        "Could not publish unreadable-audio-stub 87 fixture");
                    stubPubBackupRel = relativePathOf(stubRoot, backupPath);
                    stubPubDigest = digest(stubPub);
                    stubPubBackupDigest = digest(backupPath);

                    // Move original library aside and expose a new root with a 0-byte .flac file.
                    require(renamePath(stubRoot, stubAway) && mkpath(stubAlbum),
                        "Could not expose unscanned substitute root with new inodes");
                    {
                        require(writeAllFile(stubAlbum + "/unreadable-audio.flac"s, ""),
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
                const auto stubAwayBackup = joinPath(stubAway, std::string(stubPubBackupRel));
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    waitRatingIdle(runtime);
                    const auto mRow = queryIntent(stubMatchIntent);
                    const auto pRow = queryIntent(stubPubIntent);
                    require(mRow.size() == 1 && mRow[0][0] == std::string("0") && mRow[0][1] == std::string("0")
                        && pRow.size() == 1 && pRow[0][0] == std::string("0") && pRow[0][1] == std::string("0"),
                        "Zero-byte .flac in unscanned substitute root settled ExternalConflict during recovery");
                    require(pathExists(stubAwayBackup) && digest(stubAwayBackup) == stubPubBackupDigest,
                        "Deferred 0-byte .flac recovery disturbed side/original");
                    runtime.stop();
                }

                // Replace the 0-byte stub with corrupt non-audio bytes and a truncated header stub.
                require(removeFile(stubAlbum + "/unreadable-audio.flac"s),
                    "Could not remove 0-byte .flac stub");
                {
                    require(writeAllFile(stubAlbum + "/corrupt-audio.flac"s, "not valid flac audio payload at all"),
                        "Could not write corrupt non-audio .flac stub");
                    require(writeAllFile(stubAlbum + "/truncated-header.flac"s, "fLaC"),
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
                    require(pathExists(stubAwayBackup) && digest(stubAwayBackup) == stubPubBackupDigest,
                        "Deferred corrupt .flac recovery disturbed side/original");
                    runtime.stop();
                }

                // Zero-byte files placed at the exact original relative paths on an unscanned
                // replacement root (changed root and parent inodes) must not bypass audio checks.
                require(removeFile(stubAlbum + "/corrupt-audio.flac"s)
                    && removeFile(stubAlbum + "/truncated-header.flac"s),
                    "Could not remove corrupt .flac stubs");
                {
                    require(writeAllFile(stubAlbum + "/rated-match.flac"s, "")
                        && writeAllFile(stubAlbum + "/rated-pub.flac"s, ""),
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
                    require(pathExists(stubAwayBackup) && digest(stubAwayBackup) == stubPubBackupDigest,
                        "Deferred exact-path 0-byte recovery disturbed side/original");
                    runtime.stop();
                }

                // Exact 42-byte FLAC header (fLaC + final STREAMINFO declaring 48 kHz stereo 250ms,
                // zero audio frames) must be rejected on an unscanned substitute root even though
                // TagLib reports sample rate, channels, and duration from STREAMINFO alone.
                const auto makeHeaderOnlyFlac = []() {
                    std::string flac;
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
                        flac.push_back(static_cast<char>((packed >> shift) & 0xffu));
                    flac.append(16, '\0');
                    require(flac.size() == 42, "Header-only FLAC fixture must be exactly 42 bytes");
                    return flac;
                };
                const std::string zeroFrameFlacBytes = makeHeaderOnlyFlac();
                require(removeFile(stubAlbum + "/rated-match.flac"s)
                    && removeFile(stubAlbum + "/rated-pub.flac"s),
                    "Could not remove exact-path 0-byte stubs");
                const std::string zeroFramePath = stubAlbum + "/different.flac"s;
                {
                    require(writeAllFile(zeroFramePath, zeroFrameFlacBytes),
                        "Could not write 42-byte STREAMINFO-only FLAC stub");
                    TagLib::FileRef tlRef((zeroFramePath).c_str(), true);
                    require(!tlRef.isNull() && tlRef.audioProperties() != nullptr
                        && tlRef.audioProperties()->sampleRate() == 48000
                        && tlRef.audioProperties()->channels() == 2
                        && tlRef.audioProperties()->lengthInMilliseconds() == 250,
                        "42-byte STREAMINFO-only FLAC fixture did not trigger TagLib header properties");
                    const int probeFd = ::open((zeroFramePath).c_str(), O_RDONLY | O_CLOEXEC);
                    require(probeFd >= 0, "Could not open 42-byte FLAC fixture for frame probe");
                    const auto closeProbe = nt::makeScopeGuard([&] { close(probeFd); });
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
                    require(pathExists(stubAwayBackup) && digest(stubAwayBackup) == stubPubBackupDigest,
                        "Deferred 42-byte zero-frame FLAC recovery disturbed side/original");
                    runtime.stop();
                }

                // Forced native rescan of a substitute root containing only a 0-byte file OR only
                // the 42-byte zero-frame FLAC records a succeeded walk in ops_binding_root with
                // failed capture and zero valid captures; it must NEVER confirm the substitute root.
                struct stat subRootStat {};
                require(lstat((stubRoot).c_str(), &subRootStat) == 0,
                    "Could not stat substitute root before forced rescan");
                for (const bool testHeaderOnly : {false, true}) {
                    require(removeRecursively(stubAlbum) && mkpath(stubAlbum),
                        "Could not reset substitute album for scanned-stub test");
                    const std::string subFileName = testHeaderOnly ? "different.flac"s : "other.flac"s;
                    {
                        require(writeAllFile(stubAlbum + "/"s + subFileName,
                                testHeaderOnly ? std::string_view(zeroFrameFlacBytes) : std::string_view{}),
                            testHeaderOnly ? "Could not write 42-byte FLAC for forced rescan"
                                           : "Could not create substitute file for forced rescan");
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
                            {stubRoot, ("album/" + subFileName)});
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
                        require(pathExists(stubAwayBackup) && digest(stubAwayBackup) == stubPubBackupDigest,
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
                require(removeRecursively(stubRoot) && renamePath(stubAway, stubRoot),
                    "Could not restore original unreadable-audio-stub root");
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    runtime.scan(stubRoot);
                    require(nt::waitFor([&] {
                        const auto mRow = queryIntent(stubMatchIntent);
                        const auto pRow = queryIntent(stubPubIntent);
                        return mRow.size() == 1 && mRow[0][0] == std::string("11") && mRow[0][1] == std::string("1")
                            && pRow.size() == 1 && pRow[0][0] == std::string("12") && pRow[0][1] == std::string("1");
                    }, 10000), "Restored root after unreadable-audio stub deferral did not settle Matching and Published");
                    waitRatingIdle(runtime);
                    require(listRatingEditDirs(stubAlbum).empty(),
                        "Restored root after unreadable-audio stub deferral did not retire side/original");
                    require(digest(stubMatch) == stubMatchDigest && digest(stubPub) == stubPubDigest,
                        "Restored root after unreadable-audio stub deferral altered file digests");
                    {
                        TagLib::FileRef refM((stubMatch).c_str(), false);
                        TagLib::FileRef refP((stubPub).c_str(), false);
                        require(!refM.isNull() && refM.file()->properties().value("RATING") == TagLib::StringList("85")
                            && !refP.isNull() && refP.file()->properties().value("RATING") == TagLib::StringList("87"),
                            "Restored root after unreadable-audio stub deferral did not preserve RATING 85 and 87");
                    }
                    runtime.stop();
                }

                // Positive control: an unscanned substitute root containing a genuine playable FLAC
                // at album/different.flac must confirm reachability and settle ExternalConflict (15, 1).
                const auto validReplRoot = area + "/valid-playable-repl-root"s;
                const auto validReplAway = area + "/valid-playable-repl-away"s;
                const auto validReplAlbum = validReplRoot + "/album"s;
                const auto cleanValidRepl = nt::makeScopeGuard([&] {
                    removeRecursively(validReplRoot);
                    removeRecursively(validReplAway);
                });
                require(mkpath(validReplAlbum), "Could not create valid playable replacement root");
                const auto vrMatch = makeRated(validReplAlbum, "rated-match.flac"s, "Valid Repl Match", "1");
                const auto vrPub = makeRated(validReplAlbum, "rated-pub.flac"s, "Valid Repl Pub", "2");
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
                    auto mStage = scanner::prepareCoreRatingMirror(corePath, vrMatchIntent, mAttempt, stageRoot);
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
                    auto pStage = scanner::prepareCoreRatingMirror(corePath, vrPubIntent, pAttempt, stageRoot);
                    require(pStage.has_value(), "Could not prepare valid-repl 87 mirror");
                    auto pPub = scanner::RatingFilePublication::prepare(*pStage);
                    require(pPub.has_value() && pPub->hasStage(), "Expected staged manifest for valid-repl 87");
                    take(await<d::CoreResult<void>>([&](auto reply) {
                        take(writer->recordRatingJournal(writer->aliveToken(), pStage->claim(), pPub->manifest(), std::move(reply)));
                    }));
                    require(pPub->publish() == scanner::RatingFilePublication::State::Published,
                        "Could not publish valid-repl 87 fixture");

                    require(renamePath(validReplRoot, validReplAway) && mkpath(validReplAlbum),
                        "Could not expose unscanned genuine replacement root");
                    const auto differentPlayable = makeRated(validReplAlbum, "different.flac"s, "Genuine Replacement", "3");
                    const int playFd = ::open((differentPlayable).c_str(), O_RDONLY | O_CLOEXEC);
                    require(playFd >= 0, "Could not open genuine playable FLAC control");
                    const auto closePlay = nt::makeScopeGuard([&] { close(playFd); });
                    require(d::RatingPublicationProof::hasDecodableAudioFrame(playFd, "different.flac"),
                        "hasDecodableAudioFrame rejected genuine playable FLAC");
                }
                {
                    ScanRuntime runtime(profile, generation);
                    runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                    require(nt::waitFor([&] {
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
                    const auto artRoot = area + "/large-artwork-root"s;
                    const auto artAlbum = artRoot + "/album"s;
                    const auto cleanArt = nt::makeScopeGuard([&] { removeRecursively(artRoot); });
                    require(mkpath(artAlbum), "Could not create large-artwork regression root");

                    constexpr int coverWidth = 1850;
                    constexpr int coverHeight = 1850;
                    std::string pngBytes;
                    {
                        png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
                        require(png != nullptr, "Could not create libpng write struct");
                        png_infop info = png_create_info_struct(png);
                        require(info != nullptr, "Could not create libpng info struct");
                        const auto freePng = nt::makeScopeGuard([&] { png_destroy_write_struct(&png, &info); });
                        require(setjmp(png_jmpbuf(png)) == 0, "libpng write failed for large artwork");
                        png_set_write_fn(png, &pngBytes,
                            [](png_structp p, png_bytep data, png_size_t length) {
                                static_cast<std::string *>(png_get_io_ptr(p))->append(
                                    reinterpret_cast<const char *>(data), length);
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

                    const auto largeCoverFlac = makeRated(artAlbum, "large-cover.flac"s, "Large Cover Track", "1");
                    {
                        TagLib::FLAC::File flacFile((largeCoverFlac).c_str());
                        require(flacFile.isValid(), "Could not open FLAC fixture to embed large PNG cover");
                        auto *pic = new TagLib::FLAC::Picture();
                        pic->setType(TagLib::FLAC::Picture::FrontCover);
                        pic->setMimeType("image/png");
                        pic->setWidth(coverWidth);
                        pic->setHeight(coverHeight);
                        pic->setColorDepth(24);
                        pic->setData(TagLib::ByteVector(pngBytes.c_str(),
                            static_cast<unsigned int>(pngBytes.size())));
                        flacFile.addPicture(pic);
                        require(flacFile.save(), "Could not save FLAC fixture with > 9.5 MiB PICTURE block");
                    }
                    require(fileSizeOf(largeCoverFlac) > 9 * 1024 * 1024 + 512 * 1024,
                        "Large-cover FLAC file size did not exceed 9.5 MiB");
                    {
                        const int fd = ::open((largeCoverFlac).c_str(), O_RDONLY | O_CLOEXEC);
                        require(fd >= 0, "Could not open large-cover FLAC for frame probe");
                        const auto closeFd = nt::makeScopeGuard([&] { close(fd); });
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
                    const auto hugeCoverFlac = area + "/huge-cover-32mb.flac"s;
                    const auto cleanHuge = nt::makeScopeGuard([&] { removeFile(hugeCoverFlac); });
                    require(copyFile(largeCoverFlac, hugeCoverFlac), "Could not clone large-cover FLAC");
                    {
                        TagLib::FLAC::File flacFile((hugeCoverFlac).c_str());
                        require(flacFile.isValid(), "Could not open 32 MiB artwork test FLAC");
                        for (int extra = 0; extra < 3; ++extra) {
                            auto *pic = new TagLib::FLAC::Picture();
                            pic->setType(TagLib::FLAC::Picture::BackCover);
                            pic->setMimeType("image/png");
                            pic->setWidth(coverWidth);
                            pic->setHeight(coverHeight);
                            pic->setColorDepth(24);
                            pic->setData(TagLib::ByteVector(pngBytes.c_str(),
                                static_cast<unsigned int>(pngBytes.size())));
                            flacFile.addPicture(pic);
                        }
                        require(flacFile.save(), "Could not save > 32 MiB multi-PICTURE FLAC");
                    }
                    require(fileSizeOf(hugeCoverFlac) > 32 * 1024 * 1024,
                        "Multi-PICTURE FLAC did not exceed 32 MiB");
                    {
                        const int fd = ::open((hugeCoverFlac).c_str(), O_RDONLY | O_CLOEXEC);
                        require(fd >= 0, "Could not open > 32 MiB artwork FLAC for probe");
                        const auto closeFd = nt::makeScopeGuard([&] { close(fd); });
                        require(d::RatingPublicationProof::hasDecodableAudioFrame(fd, "huge-cover-32mb.flac"),
                            "hasDecodableAudioFrame rejected playable FLAC with > 32 MiB embedded artwork");
                    }

                    // Negative control: > 9.5 MiB PICTURE block with zero audio frames must still be rejected.
                    const auto artZeroFrameFlac = area + "/large-cover-zero-frames.flac"s;
                    const auto cleanArtZero = nt::makeScopeGuard([&] { removeFile(artZeroFrameFlac); });
                    {
                        std::string noAudio = zeroFrameFlacBytes;
                        noAudio[4] = 0x00; // STREAMINFO is not the last metadata block.
                        const std::uint32_t picLen = static_cast<std::uint32_t>(pngBytes.size());
                        const char picHdr[4] = {
                            char(0x86),
                            char((picLen >> 16) & 0xffu),
                            char((picLen >> 8) & 0xffu),
                            char(picLen & 0xffu),
                        };
                        std::string combined;
                        combined.reserve(noAudio.size() + 4 + pngBytes.size());
                        combined.append(noAudio);
                        combined.append(picHdr, 4);
                        combined.append(pngBytes);
                        require(writeAllFile(artZeroFrameFlac, combined),
                            "Could not write large-artwork zero-frame FLAC fixture");
                    }
                    {
                        const int fd = ::open((artZeroFrameFlac).c_str(), O_RDONLY | O_CLOEXEC);
                        require(fd >= 0, "Could not open large-artwork zero-frame FLAC for probe");
                        const auto closeFd = nt::makeScopeGuard([&] { close(fd); });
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
                            {artRoot});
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
                    std::string artPubDigest;
                    {
                        auto writer = open(path, d::DomainOpen::ExistingPair);
                        const auto pOut = take(submit<d::CoreCommandOutcome>(*writer,
                            ratingCommand(corePath, largeCoverFlac, id("edit"), 87)));
                        artPubIntent = pOut.ratingTargets.front().id;
                        const auto pAttempt = id("edit");
                        take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{pAttempt,
                            d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, artPubIntent, {}}, {}}));
                        auto pStage = scanner::prepareCoreRatingMirror(corePath, artPubIntent, pAttempt, stageRoot);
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
                        require(!listRatingEditDirs(artAlbum).empty(),
                            "Expected pending side/original before restarted recovery on > 9.5 MiB artwork FLAC");
                    }
                    {
                        ScanRuntime runtime(profile, generation);
                        runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                        require(nt::waitFor([&] {
                            const auto row = queryIntent(artPubIntent);
                            return row.size() == 1 && row[0][0] == std::string("12") && row[0][1] == std::string("1");
                        }, 10000), "Interrupted 87 publication on > 9.5 MiB artwork FLAC did not recover to Published (12, 1)");
                        waitRatingIdle(runtime);
                        require(listRatingEditDirs(artAlbum).empty(),
                            "Recovered > 9.5 MiB artwork FLAC did not retire side/original");
                        require(digest(largeCoverFlac) == artPubDigest,
                            "Recovered > 9.5 MiB artwork FLAC altered published digest");
                        TagLib::FileRef ref((largeCoverFlac).c_str(), false);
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
                    const auto opusRoot = area + "/opus-preskip-root"s;
                    const auto opusAlbum = opusRoot + "/album"s;
                    const auto cleanOpus = nt::makeScopeGuard([&] { removeRecursively(opusRoot); });
                    require(mkpath(opusAlbum), "Could not create Opus pre-skip regression root");

                    const auto opusPath = opusAlbum + "/preskip.opus"s;
                    const auto ffmpeg = nt::runProcess("ffmpeg", {
                        "-nostdin", "-v", "error", "-y",
                        "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000:duration=2",
                        "-ac", "1", "-ar", "48000",
                        "-c:a", "libopus", "-frame_duration", "2.5",
                        "-metadata", "TITLE=PreSkip Opus Track",
                        "-metadata", "ARTIST=PreSkip Artist",
                        "-metadata", "ALBUM=PreSkip Album",
                        "-metadata", "TRACKNUMBER=1",
                        "-metadata", "RATING=85",
                        "-metadata", "FMPS_RATING=0.85",
                        opusPath,
                    }, 15000);
                    require(ffmpeg.ok(),
                        "Could not generate 2.5 ms-packet Opus fixture: " + ffmpeg.stderrData);

                    // Patch OpusHead pre_skip to 5760 samples and recompute the first Ogg page CRC.
                    {
                        std::string bytes = fileContents(opusPath);
                        require(bytes.size() > 64 && bytes.starts_with("OggS"),
                            "Generated Opus fixture did not start with an Ogg page");
                        const auto segCount = static_cast<std::uint8_t>(bytes[26]);
                        const std::size_t payloadOff = 27u + segCount;
                        std::size_t payloadLen = 0;
                        require(bytes.size() > payloadOff + 19, "Ogg OpusHead page too short");
                        for (int i = 0; i < segCount; ++i)
                            payloadLen += static_cast<std::uint8_t>(bytes[27 + i]);
                        const std::size_t pageLen = payloadOff + payloadLen;
                        require(bytes.size() >= pageLen
                            && bytes.substr(payloadOff, 8) == "OpusHead",
                            "First Ogg page did not contain OpusHead");
                        constexpr std::uint16_t highPreSkip = 5760u;
                        bytes[payloadOff + 10] = static_cast<char>(highPreSkip & 0xffu);
                        bytes[payloadOff + 11] = static_cast<char>((highPreSkip >> 8) & 0xffu);
                        bytes[22] = 0;
                        bytes[23] = 0;
                        bytes[24] = 0;
                        bytes[25] = 0;
                        std::uint32_t crc = 0;
                        for (std::size_t i = 0; i < pageLen; ++i) {
                            crc ^= static_cast<std::uint32_t>(static_cast<std::uint8_t>(bytes[i])) << 24;
                            for (int bit = 0; bit < 8; ++bit)
                                crc = (crc & 0x80000000u) ? ((crc << 1) ^ 0x04c11db7u) : (crc << 1);
                        }
                        bytes[22] = static_cast<char>(crc & 0xffu);
                        bytes[23] = static_cast<char>((crc >> 8) & 0xffu);
                        bytes[24] = static_cast<char>((crc >> 16) & 0xffu);
                        bytes[25] = static_cast<char>((crc >> 24) & 0xffu);
                        require(writeAllFile(opusPath, bytes),
                            "Could not rewrite patched OpusHead pre_skip page");
                    }

                    {
                        const int fd = ::open((opusPath).c_str(), O_RDONLY | O_CLOEXEC);
                        require(fd >= 0, "Could not open high pre-skip Opus for frame probe");
                        const auto closeFd = nt::makeScopeGuard([&] { close(fd); });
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
                        const auto zfPath = area + "/preskip-zero-frame-control.flac"s;
                        const auto cleanZf = nt::makeScopeGuard([&] { removeFile(zfPath); });
                        require(writeAllFile(zfPath, zeroFrameFlacBytes),
                            "Could not write 42-byte zero-frame FLAC control");
                        const int zfd = ::open((zfPath).c_str(), O_RDONLY | O_CLOEXEC);
                        require(zfd >= 0, "Could not open 42-byte zero-frame FLAC control");
                        const auto closeZfd = nt::makeScopeGuard([&] { close(zfd); });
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
                        const auto restoreEnv = nt::makeScopeGuard([&] {
                            if (hadPrevEnv)
                                ::setenv("MUZAITEN_AUDIO_VERIFY_MODULE", savedEnv.c_str(), 1);
                            else
                                ::unsetenv("MUZAITEN_AUDIO_VERIFY_MODULE");
                        });

                        const int validFd = ::open((opusPath).c_str(), O_RDONLY | O_CLOEXEC);
                        require(validFd >= 0, "Could not open valid Opus for audio-verify module checks");
                        const auto closeValidFd = nt::makeScopeGuard([&] { close(validFd); });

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
                            const std::string opusNative = opusPath;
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
                        const auto badModPath = area + "/not-a-shared-module.txt"s;
                        const auto cleanBadMod = nt::makeScopeGuard([&] { removeFile(badModPath); });
                        {
                            require(writeAllFile(badModPath, "plain text, not an ELF shared object\n"),
                                "Could not write invalid audio-verify module fixture");
                        }
                        ::setenv("MUZAITEN_AUDIO_VERIFY_MODULE",
                            (badModPath).c_str(), 1);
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
                            {opusRoot});
                        require(capState.size() == 1
                            && capState[0][0] == std::string("1")
                            && capState[0][1] == std::string("0")
                            && capState[0][2] == std::string("1")
                            && capState[0][3] == std::string("0"),
                            "High pre-skip Opus scan did not produce clean capture with zero ops_file_failure");
                    }

                    std::int64_t opusPubIntent = 0;
                    std::string opusPubDigest;
                    {
                        auto writer = open(path, d::DomainOpen::ExistingPair);
                        const auto pOut = take(submit<d::CoreCommandOutcome>(*writer,
                            ratingCommand(corePath, opusPath, id("edit"), 87)));
                        opusPubIntent = pOut.ratingTargets.front().id;
                        const auto pAttempt = id("edit");
                        take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{pAttempt,
                            d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, opusPubIntent, {}}, {}}));
                        auto pStage = scanner::prepareCoreRatingMirror(corePath, opusPubIntent, pAttempt, stageRoot);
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
                        require(!listRatingEditDirs(opusAlbum).empty(),
                            "Expected pending side/original before restarted recovery on high pre-skip Opus");
                    }
                    {
                        ScanRuntime runtime(profile, generation);
                        runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                        require(nt::waitFor([&] {
                            const auto row = queryIntent(opusPubIntent);
                            return row.size() == 1 && row[0][0] == std::string("12") && row[0][1] == std::string("1");
                        }, 10000), "Interrupted 87 publication on high pre-skip Opus did not recover to Published (12, 1)");
                        waitRatingIdle(runtime);
                        require(listRatingEditDirs(opusAlbum).empty(),
                            "Recovered high pre-skip Opus did not retire side/original");
                        require(digest(opusPath) == opusPubDigest,
                            "Recovered high pre-skip Opus altered published digest");
                        TagLib::FileRef ref((opusPath).c_str(), false);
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
                    const auto raceRoot = area + "/stale-conflict-race-root"s;
                    const auto cleanRace = nt::makeScopeGuard([&] {
                        {
                            std::lock_guard lock(placementHookMutex);
                            onRatingSettlementSelect = {};
                            onRatingSettlementUpdate = {};
                            ratingSettlementSelectSkip = 0;
                            ratingSettlementUpdateSkip = 0;
                        }
                        removeRecursively(raceRoot);
                    });
                    const auto makeAlbumTrack = [&](const std::string &albumName, const std::string &fileName, const char *title) {
                        const auto dir = raceRoot + "/"s + albumName;
                        require(mkpath(dir), "Could not create stale-conflict race album");
                        return makeRated(dir, fileName, title, "1");
                    };

                    const auto selMatch = makeAlbumTrack("sel-match"s, "rated.flac"s, "Select Race Match");
                    const auto selPub = makeAlbumTrack("sel-pub"s, "rated.flac"s, "Select Race Pub");
                    const auto commitMatch = makeAlbumTrack("commit-match"s, "rated.flac"s, "Commit Race Match");
                    const auto commitPub = makeAlbumTrack("commit-pub"s, "rated.flac"s, "Commit Race Pub");
                    const auto replRaceMatch = makeAlbumTrack("repl-race-match"s, "rated.flac"s, "Present Race Match");
                    const auto replRacePub = makeAlbumTrack("repl-race-pub"s, "rated.flac"s, "Present Race Pub");
                    const auto genDelMatch = makeAlbumTrack("gen-del"s, "rated.flac"s, "Genuine Delete Match");
                    const auto genReplPub = makeAlbumTrack("gen-repl"s, "rated.flac"s, "Genuine Replace Pub");
                    makeRated(raceRoot, "sibling.flac"s, "Race Sibling", "9");
                    {
                        ScanRuntime runtime(profile, generation);
                        runtime.scan(raceRoot);
                        runtime.stop();
                    }

                    const auto stageRaceMatch = [&](d::DomainCoordinator &writer, const std::string &filePath) {
                        const auto out = take(submit<d::CoreCommandOutcome>(writer,
                            ratingCommand(corePath, filePath, id("edit"), 85)));
                        const auto intentId = out.ratingTargets.front().id;
                        const auto attemptId = id("edit");
                        take(submit<d::CoreCommandOutcome>(writer, d::CoreCommand{attemptId,
                            d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                        auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot);
                        require(stage.has_value(), "Could not prepare race 85 mirror");
                        auto pub = scanner::RatingFilePublication::prepare(*stage);
                        require(pub.has_value() && !pub->hasStage(), "Expected no-op manifest for race 85");
                        take(await<d::CoreResult<void>>([&](auto reply) {
                            take(writer.recordRatingJournal(writer.aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                        }));
                        return intentId;
                    };
                    const auto stageRacePub = [&](d::DomainCoordinator &writer, const std::string &filePath,
                        std::string *backupOut = nullptr) {
                        const auto out = take(submit<d::CoreCommandOutcome>(writer,
                            ratingCommand(corePath, filePath, id("edit"), 87)));
                        const auto intentId = out.ratingTargets.front().id;
                        const auto attemptId = id("edit");
                        take(submit<d::CoreCommandOutcome>(writer, d::CoreCommand{attemptId,
                            d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                        auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot);
                        require(stage.has_value(), "Could not prepare race 87 mirror");
                        auto pub = scanner::RatingFilePublication::prepare(*stage);
                        require(pub.has_value() && pub->hasStage(), "Expected staged manifest for race 87");
                        if (backupOut)
                            *backupOut = std::string(pub->originalBackupPath().c_str());
                        take(await<d::CoreResult<void>>([&](auto reply) {
                            take(writer.recordRatingJournal(writer.aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                        }));
                        require(pub->publish() == scanner::RatingFilePublication::State::Published,
                            "Could not publish race 87 fixture");
                        return intentId;
                    };

                    // Cases 2a & 2b: album renamed aside, restored at settlement SELECT or beforeCommit.
                    struct AlbumRaceCase {
                        std::string filePath;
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
                        require(lstat((rc.filePath).c_str(), &origStat) == 0,
                            "Could not stat stale-conflict race fixture");
                        const auto albumDir = parentDir(rc.filePath);
                        const auto asideDir = albumDir + "-aside"s;
                        require(renamePath(albumDir, asideDir),
                            "Could not rename album aside for stale-conflict race");
                        std::atomic_int hookFired{0};
                        {
                            std::lock_guard lock(placementHookMutex);
                            auto restoreHook = [asideDir, albumDir, &hookFired] {
                                require(renamePath(asideDir, albumDir),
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
                            require(nt::waitFor([&] {
                                const auto row = queryIntent(raceIntent);
                                return row.size() == 1 && row[0][0] == expectedDisp && row[0][1] == std::string("1");
                            }, 10000), std::string("Stale ExternalConflict race did not recover cleanly for ") + rc.label);
                            waitRatingIdle(runtime);
                            runtime.stop();
                        }
                        require(hookFired.load() == 1,
                            std::string("Settlement race hook did not fire exactly once for ") + rc.label);
                        struct stat restoredStat {};
                        require(lstat((rc.filePath).c_str(), &restoredStat) == 0
                            && restoredStat.st_ino == origStat.st_ino
                            && digest(rc.filePath) == expectedDigest,
                            std::string("Recovered file identity or digest changed for ") + rc.label);
                        require(listRatingEditDirs(albumDir).empty(),
                            std::string("Recovered publication retained side/original for ") + rc.label);
                        TagLib::FileRef ref((rc.filePath).c_str(), false);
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
                        require(lstat((targetFile).c_str(), &origStat) == 0,
                            "Could not stat present-file conflict race fixture");
                        const auto albumDir = parentDir(targetFile);
                        const auto asideDir = albumDir + "-aside"s;
                        const auto trashDir = albumDir + "-temp-repl"s;
                        require(renamePath(albumDir, asideDir) && mkpath(albumDir),
                            "Could not substitute temporary replacement album for present-file conflict race");
                        makeRated(albumDir, "rated.flac"s, "Temporary Replacement", "7");
                        std::atomic_int hookFired{0};
                        {
                            std::lock_guard lock(placementHookMutex);
                            ratingSettlementSelectSkip = 0;
                            onRatingSettlementSelect = [albumDir, asideDir, trashDir, &hookFired] {
                                require(renamePath(albumDir, trashDir)
                                    && renamePath(asideDir, albumDir),
                                    "Could not restore original album over present-file replacement inside SELECT hook");
                                hookFired.fetch_add(1);
                            };
                        }
                        {
                            ScanRuntime runtime(profile, generation);
                            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                            const std::string expectedDisp = isPub ? "12" : "11";
                            require(nt::waitFor([&] {
                                const auto row = queryIntent(raceIntent);
                                return row.size() == 1 && row[0][0] == expectedDisp && row[0][1] == std::string("1");
                            }, 10000), "Present-file conflict race did not recover cleanly after file restoration");
                            waitRatingIdle(runtime);
                            runtime.stop();
                        }
                        removeRecursively(trashDir);
                        struct stat restoredStat {};
                        require(hookFired.load() == 1
                            && lstat((targetFile).c_str(), &restoredStat) == 0
                            && restoredStat.st_ino == origStat.st_ino
                            && digest(targetFile) == expectedDigest
                            && listRatingEditDirs(albumDir).empty(),
                            "Present-file conflict race did not preserve original file and retire side directory");
                    }

                    // Case 2d: genuine deletion and genuine replacement controls still settle ExternalConflict (15, 1).
                    {
                        std::int64_t delIntent = 0, replIntent = 0;
                        std::string genBackupPath;
                        const auto genOrigDigest = digest(genReplPub);
                        {
                            auto writer = open(path, d::DomainOpen::ExistingPair);
                            delIntent = stageRaceMatch(*writer, genDelMatch);
                            replIntent = stageRacePub(*writer, genReplPub, &genBackupPath);
                        }
                        const auto permanentRepl = makeRated(raceRoot, "perm-repl.flac"s, "Permanent Replacement", "8");
                        const auto permanentReplDigest = digest(permanentRepl);
                        require(removeFile(genDelMatch)
                            && std::rename((permanentRepl).c_str(),
                                (genReplPub).c_str()) == 0,
                            "Could not set up genuine deletion and replacement controls");
                        {
                            ScanRuntime runtime(profile, generation);
                            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                            require(nt::waitFor([&] {
                                const auto dRow = queryIntent(delIntent);
                                const auto rRow = queryIntent(replIntent);
                                return dRow.size() == 1 && dRow[0][0] == std::string("15") && dRow[0][1] == std::string("1")
                                    && rRow.size() == 1 && rRow[0][0] == std::string("15") && rRow[0][1] == std::string("1");
                            }, 10000), "Genuine deletion and replacement controls did not settle ExternalConflict (15, 1)");
                            waitRatingIdle(runtime);
                            runtime.stop();
                        }
                        require(digest(genReplPub) == permanentReplDigest
                            && pathExists(genBackupPath) && digest(genBackupPath) == genOrigDigest,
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
            const auto targetPath = joinPath(subDir, "retarget-stranger-slot.flac"s);
            media(subDir, "retarget-stranger-slot.flac"s);
            retag(targetPath, "Retarget Stranger Slot", "1", {});
            {
                TagLib::FileRef ref((targetPath).c_str(), false);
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
                TagLib::FileRef ref((targetPath).c_str(), false);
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
                TagLib::FileRef ref((targetPath).c_str(), false);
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
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot);
                require(stage.has_value(), "Could not prepare retarget-stranger rating mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare retarget-stranger publication");
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish retarget-stranger fixture");

                const auto savedPublished = area + "/saved-retarget-stranger.flac"s;
                const auto strangerPath = area + "/stranger-retarget-slot.flac"s;
                const auto ffmpeg = nt::runProcess("ffmpeg", {"-v"s, "error"s, "-f"s, "lavfi"s,
                    "-i"s, "sine=frequency=947:sample_rate=48000"s,
                    "-t"s, "0.35"s, "-threads"s, "1"s, "-c:a"s, "flac"s, strangerPath}, 10000);
                require(ffmpeg.ok(),
                    "Could not create replacement for retarget-stranger test");
                {
                    TagLib::FileRef ref((strangerPath).c_str(), false);
                    require(!ref.isNull(), "Could not tag replacement disc 3 for retarget-stranger test");
                    TagLib::PropertyMap props;
                    props.insert("TITLE", TagLib::String("Retarget Stranger"));
                    props.insert("ALBUM", TagLib::String("Retarget Stranger Album"));
                    props.insert("DISCNUMBER", TagLib::String("3"));
                    props.insert("TRACKNUMBER", TagLib::String("1"));
                    require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                        "Could not save replacement disc 3 tags for retarget-stranger test");
                }
                require(renamePath(targetPath, savedPublished) && renamePath(strangerPath, targetPath),
                    "Could not swap replacement into retarget-stranger path");
                runScannerCapture(*writer, targetPath, relPath, true);
                const auto strangerD3 = capture(corePath, mediaRoot, relPath);
                require(strangerD3.capture.recording != disc1.capture.recording && strangerD3.capture.track.has_value(),
                    "Replacement disc 3 capture did not detach from original recording");
                strangerDisc3Track = *strangerD3.capture.track;
                strangerDisc3Edition = strangerD3.edition;

                // Advance replacement to disc 4 so replacement's disc-3 file-of becomes Inactive (0).
                {
                    TagLib::FileRef ref((targetPath).c_str(), false);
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
                require(renamePath(targetPath, strangerPath) && renamePath(savedPublished, targetPath),
                    "Could not restore published inode for retarget-stranger test");
                removeFile(strangerPath);
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(nt::waitFor([&] {
                    const auto rows = coreSql(profile, generation,
                        "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                        "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                        {std::to_string(intentId)});
                    return rows.size() == 1 && rows[0][0] == std::string("12") && rows[0][1] == std::string("1");
                }, 10000), "Retarget-stranger bounce recovery did not settle Published (12, 1)");
                waitRatingIdle(runtime);
                require(listRatingEditDirs(subDir).empty(),
                    "Retarget-stranger bounce recovery did not retire side directory");

                // Setting DISCNUMBER=1 must still reuse original disc 1 slot (same-capture provenance).
                {
                    TagLib::FileRef ref((targetPath).c_str(), false);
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
                    TagLib::FileRef ref((targetPath).c_str(), false);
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
            const auto unposPath = joinPath(subDir, "retarget-stranger-unpos.flac"s);
            media(subDir, "retarget-stranger-unpos.flac"s);
            {
                TagLib::FileRef ref((unposPath).c_str(), false);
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
                auto stage = scanner::prepareCoreRatingMirror(corePath, unposIntent, attemptId, stageRoot);
                require(stage.has_value(), "Could not prepare unpositioned retarget-stranger mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare unpositioned retarget-stranger publication");
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish unpositioned retarget-stranger fixture");

                const auto savedPublished = area + "/saved-retarget-unpos.flac"s;
                const auto strangerPath = area + "/stranger-retarget-unpos.flac"s;
                const auto ffmpeg = nt::runProcess("ffmpeg", {"-v"s, "error"s, "-f"s, "lavfi"s,
                    "-i"s, "sine=frequency=967:sample_rate=48000"s,
                    "-t"s, "0.35"s, "-threads"s, "1"s, "-c:a"s, "flac"s, strangerPath}, 10000);
                require(ffmpeg.ok(),
                    "Could not create replacement for unpositioned retarget-stranger test");
                {
                    TagLib::FileRef ref((strangerPath).c_str(), false);
                    require(!ref.isNull(), "Could not tag unpositioned test replacement disc 3");
                    TagLib::PropertyMap props;
                    props.insert("TITLE", TagLib::String("Unpos Stranger"));
                    props.insert("ALBUM", TagLib::String("Unpos Stranger Album"));
                    props.insert("DISCNUMBER", TagLib::String("3"));
                    props.insert("TRACKNUMBER", TagLib::String("1"));
                    require(ref.file()->setProperties(props).isEmpty() && ref.file()->save(),
                        "Could not save unpositioned test replacement disc 3 tags");
                }
                require(renamePath(unposPath, savedPublished) && renamePath(strangerPath, unposPath),
                    "Could not swap replacement into unpositioned retarget-stranger path");
                runScannerCapture(*writer, unposPath, unposRel, true);
                const auto strangerD3 = readPlainCapture(mediaRoot, unposRel);
                require(strangerD3.recording != unposOrig.recording && strangerD3.track.has_value(),
                    "Replacement capture did not detach from unpositioned original");
                unposStrangerTrack = *strangerD3.track;
                {
                    TagLib::FileRef ref((unposPath).c_str(), false);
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
                require(renamePath(unposPath, strangerPath) && renamePath(savedPublished, unposPath),
                    "Could not restore published inode for unpositioned retarget-stranger test");
                removeFile(strangerPath);
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(nt::waitFor([&] {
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
            const auto targetPath = joinPath(subDir, std::string(stem + ".flac"));
            const char *sharedRecMbid = rescanBeforeRecovery
                ? "00000000-0000-4000-8000-000000000912"
                : "00000000-0000-4000-8000-000000000911";
            const char *origRelMbid = rescanBeforeRecovery
                ? "00000000-0000-4000-8000-00000000092a"
                : "00000000-0000-4000-8000-00000000091a";
            const char *altRelMbid = rescanBeforeRecovery
                ? "00000000-0000-4000-8000-00000000092b"
                : "00000000-0000-4000-8000-00000000091b";
            media(subDir, std::string(stem + ".flac"));
            const auto tagPositioned = [](const std::string &filePath, const char *title, const char *album,
                const char *disc, const char *recMbid, const char *relMbid, const char *rating, const char *fmps) {
                TagLib::FileRef ref((filePath).c_str(), false);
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
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot);
                require(stage.has_value(), "Could not prepare post-auth positioned mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare post-auth positioned publication");
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish post-auth positioned fixture");

                const auto savedPublished = area + "/saved-"s + std::string(stem) + ".flac"s;
                const auto altPath = media(dirPath(area), "alt-"s + std::string(stem) + ".flac"s);
                tagPositioned(altPath, "PostAuth Alternate", "Release B", "3", sharedRecMbid, altRelMbid, nullptr, nullptr);
                require(renamePath(targetPath, savedPublished) && renamePath(altPath, targetPath),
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

                require(renamePath(targetPath, altPath) && renamePath(savedPublished, targetPath),
                    "Could not restore published inode for post-auth positioned test");
                removeFile(altPath);
                if (rescanBeforeRecovery) {
                    runScannerCapture(*writer, targetPath, relPath, false);
                }
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(nt::waitFor([&] {
                    const auto rows = coreSql(profile, generation,
                        "SELECT i.disposition, p.settled FROM ops_rating_intent i "
                        "LEFT JOIN ops_rating_publication p ON p.intent=i.intent WHERE i.intent=?1",
                        {std::to_string(intentId)});
                    return rows.size() == 1 && rows[0][0] == std::string("12") && rows[0][1] == std::string("1");
                }, 10000), "Post-auth positioned recovery did not settle Published (12, 1)");
                waitRatingIdle(runtime);
                require(listRatingEditDirs(subDir).empty(),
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
                require(listRatingEditDirs(subDir).empty(),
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
            const auto unposPath = joinPath(subDir, "postauth-unpos.flac"s);
            const char *unposRecMbid = "00000000-0000-4000-8000-000000000931";
            media(subDir, "postauth-unpos.flac"s);
            {
                TagLib::FileRef ref((unposPath).c_str(), false);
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
                auto stage = scanner::prepareCoreRatingMirror(corePath, unposIntent, attemptId, stageRoot);
                require(stage.has_value(), "Could not prepare post-auth unpositioned mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare post-auth unpositioned publication");
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish post-auth unpositioned fixture");

                const auto savedPublished = area + "/saved-postauth-unpos.flac"s;
                const auto altPath = media(dirPath(area), "alt-postauth-unpos.flac"s);
                {
                    TagLib::FileRef ref((altPath).c_str(), false);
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
                require(renamePath(unposPath, savedPublished) && renamePath(altPath, unposPath),
                    "Could not swap alternate into unpositioned post-auth path");
                runScannerCapture(*writer, unposPath, unposRel, false);
                const auto altCap = capture(corePath, mediaRoot, unposRel);
                require(altCap.capture.recording == unposOrig.recording && altCap.capture.track.has_value(),
                    "Alternate capture did not record post-auth track on unpositioned original recording");
                altUnposTrack = *altCap.capture.track;
                altUnposEdition = altCap.edition;

                require(renamePath(unposPath, altPath) && renamePath(savedPublished, unposPath),
                    "Could not restore published unpositioned inode");
                removeFile(altPath);
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(nt::waitFor([&] {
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
                require(listRatingEditDirs(subDir).empty(),
                    "Second ordinary rating on recovered unpositioned original left side directory behind");
                {
                    TagLib::FileRef ref((unposPath).c_str(), false);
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
                    TagLib::FileRef ref((unposPath).c_str(), false);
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
            const auto prooflessRoot = area + "/proofless-root"s;
            const auto prooflessSub = prooflessRoot + "/sub"s;
            require(mkpath(prooflessSub), "Missing proofless-root fixture directory");
            const auto prooflessFile = media(dirPath(prooflessSub), "steady.flac"s);
            retag(prooflessFile, "Proofless Root Track", "1", {});
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(prooflessRoot, false, false, true);
                runtime.stop();
            }
            const auto oldCap = capture(corePath, prooflessRoot, "sub/steady.flac");
            struct stat oldRootStat {}, newRootStat {};
            require(lstat((prooflessRoot).c_str(), &oldRootStat) == 0,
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
            const auto leafBefore = scanPathWitness(prooflessFile);
            const auto previousRoot = prooflessRoot + "-previous"s;
            require(renamePath(prooflessRoot, previousRoot) && mkdirOne(prooflessRoot)
                && renamePath(previousRoot + "/sub"s, prooflessSub),
                "Could not replace proofless scan root directory");
            require(lstat((prooflessRoot).c_str(), &newRootStat) == 0
                && newRootStat.st_ino != oldRootStat.st_ino, "Replacement root kept old inode");
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto liveWitness = scanPathWitness(prooflessFile).value();
                const auto scan = take(submit<d::CoreCommandOutcome>(*writer,
                    d::CoreCommand{id("edit"), d::BeginFileScan{prooflessRoot}, {}}));
                const auto placed = take(submit<d::CoreCommandOutcome>(*writer,
                    d::CoreCommand{id("edit"), d::UpdateFilePlacements{*scan.fileScan,
                        {{"sub/steady.flac", oldCap.placement.handle.version, liveWitness.signature, true}}}, {}}));
                Track track;
                MetadataBlob::FullMetadata meta;
                require(TagReader().readObserved(prooflessFile, liveWitness.signature, track, meta)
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
                && scanPathWitness(prooflessFile) == leafBefore,
                "Proofless capture after root replacement retained stale root_inode or whole digest");
        }

        // Negative control: independent replacement scanned before recovery must NOT advance ops_binding_source.
        {
            const auto srcPath = media(subDir, "race-ext-a.flac"s);
            retag(srcPath, "Race Independent Track", "1", {});
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto orig = capture(corePath, mediaRoot, "sub/race-ext-a.flac");
            const auto dstPath = joinPath(subDir, "race-ext-b.flac"s);
            require(renamePath(srcPath, dstPath), "Could not move independent-replacement race fixture");
            {
                ScanRuntime runtime(profile, generation);
                runtime.scan(mediaRoot);
                runtime.stop();
            }
            const auto movedCap = capture(corePath, mediaRoot, "sub/race-ext-b.flac");
            const auto preSourceHex = digest(dstPath);
            std::int64_t intentId = 0;
            std::string backupPath;
            std::string replacementDigest;
            {
                auto writer = open(path, d::DomainOpen::ExistingPair);
                const auto editId = id("edit");
                const auto outcome = take(submit<d::CoreCommandOutcome>(*writer, ratingCommand(corePath, dstPath, editId, 88)));
                intentId = outcome.ratingTargets.front().id;
                const auto attemptId = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{attemptId,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
                auto stage = scanner::prepareCoreRatingMirror(corePath, intentId, attemptId, stageRoot);
                require(stage.has_value(), "Could not prepare independent-replacement mirror");
                auto pub = scanner::RatingFilePublication::prepare(*stage);
                require(pub.has_value(), "Could not prepare independent-replacement publication");
                backupPath = pub->originalBackupPath();
                take(await<d::CoreResult<void>>([&](auto reply) {
                    take(writer->recordRatingJournal(writer->aliveToken(), stage->claim(), pub->manifest(), std::move(reply)));
                }));
                require(pub->publish() == scanner::RatingFilePublication::State::Published,
                    "Could not publish independent-replacement fixture");
                const auto extFile = media(dirPath(area), "race-independent-replacement.flac"s);
                retag(extFile, "Completely Different Song", "9", {});
                replacementDigest = digest(extFile);
                require(std::rename((extFile).c_str(), (dstPath).c_str()) == 0,
                    "Could not install independent replacement");
                runScannerCapture(*writer, dstPath, "sub/race-ext-b.flac", true);
            }
            {
                ScanRuntime runtime(profile, generation);
                runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
                require(nt::waitFor([&] {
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
            for (const auto &side : listRatingEditDirs(subDir))
                removeRecursively(joinPath(subDir, side));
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
        require(!take(take(d::CoreStore::open(corePath)).ratingSelection(plain)).has_value(),
            "Genuine multi-edition conflict on non-inherited file was not rejected");
    }
    std::cout << "Moved rated file tracking, ungrouped/MBID-grouped move rating, and multi-edition negative control passed\n";
}

d::CoreCommand bindingCommand(const d::CorePath &path, const std::string &root, std::string name)
{
    const auto core = take(d::CoreStore::open(path));
    const auto cut = take(core.installation());
    return {std::move(name), d::ApplyFileBindings{cut.localGeneration, take(core.committedWriteStamp()), 27,
        {root}, true, true, true, true, 64}, cut.frontier};
}

int dropBinding(const char *generationId, const char *root)
{
    const auto profile = StoreGeneration::select();
    const auto generation = take(d::GenerationId::parse(generationId));
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    auto writer = open(path, d::DomainOpen::ExistingPair);
    auto command = bindingCommand(path.corePath(), std::string(root), "recover-binding-command");
    dropBindingAck = true;
    take(submit<d::CoreCommandOutcome>(*writer, std::move(command)));
    throw std::runtime_error("Binding unexpectedly acknowledged after injected process loss");
}

void checkBindingCommit(muzaiten::test::ProcessCoordinator &owner, const d::HistoryPath &path,
    const std::string &root, const std::string &recording)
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
    const auto process = nt::runProcess(selfExePath(),
        {"--drop-binding-ack", generation, root}, 20000);
    require(!process.timedOut && process.error.empty() && process.termSignal != 0
        && process.stdoutData.contains("Binding committed before acknowledgement"),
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
    explicit MediaWrites(const std::string &root) : descriptor(inotify_init1(IN_NONBLOCK | IN_CLOEXEC))
    {
        require(descriptor >= 0, "Cannot monitor private media opens");
        require(inotify_add_watch(descriptor, (root).c_str(), IN_CLOSE_WRITE) >= 0,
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
    nt::TempDir scratch;
    require(scratch.isValid() && setEnvVar("MUZAITEN_STATE_ROOT", joinPath(scratch, "profile"s)),
        "Missing isolated binding profile");
    const auto profile = StoreGeneration::select();
    const auto generation = d::GenerationId::mint();
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    const auto &corePath = path.corePath();
    auto owner = open(path, d::DomainOpen::InitializePair);
    const auto origin = take(take(d::CoreStore::open(corePath)).installation()).writerOrigin;
    owner.reset();
    require(mkdirOne(joinPath(dirPath(scratch), "music"s)), "Missing private binding audio root");
    const std::string album(joinPath(scratch, "music"s));
    const auto a = media(album, "a.flac"s), b = media(album, "b.flac"s), c = media(album, "c.flac"s);
    retag(c, "Third", "3", beforeCode);
    retag(a, "First", "1", beforeCode);
    retag(b, "Second", "2", beforeCode);
    const auto firstDigest = digest(a);
    const MediaWrites writes(dirPath(album));
    const auto identifier = recordingKey(beforeCode);
    const auto derived = m::TypeId::forAuthorityRecord(identifier).format();
    const auto imported = id("origin");
    Captured first, second, third;
    {
        ScanRuntime runtime(profile, generation);
        setting(runtime, "core.binding.file-tag-identifiers/1"s, "false"s);
        require(runtime.scan(dirPath(album), false, false, true).enumerated == 3,
            "The selected scanner did not enumerate the complete bucket");
        first = capture(corePath, dirPath(album), "a.flac");
        second = capture(corePath, dirPath(album), "b.flac");
        third = capture(corePath, dirPath(album), "c.flac");
        auto core = take(d::CoreStore::open(corePath));
        require(!take(core.find(derived)) && take(core.linkHeads({first.capture.recording, "identified-by",
            d::LiteralTarget{identifier}})).state == d::LinkState::Inactive,
            "Disabled tag policy exposed an identifier or minted authority");
        setting(runtime, "core.binding.file-tag-identifiers/1"s, "true"s);
        setting(runtime, "core.binding.changeLimit"s, "1"s);
        runtime.scan(dirPath(album));
        {
            const auto cut = take(d::CoreStore::open(corePath));
            for (const auto *file : {&first, &second, &third}) {
                require(take(cut.linkHeads({file->capture.recording, "identified-by",
                    d::LiteralTarget{identifier}})).state == d::LinkState::Inactive, "Over-budget tag policy wrote a subset");
            }
        }
        require(std::ranges::contains(runtime.notices, "File binding change limit exceeded"s),
            "The breaker did not explain the withheld plan: " + joinStrings(runtime.notices, " / "));
        runtime.stop();
    }
    owner = open(path, d::DomainOpen::ExistingPair);
    auto selected = bindingCommand(corePath, dirPath(album), "operator-selected-one-identifier");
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
        setting(runtime, "core.binding.changeLimit"s, "64"s);
        require(runtime.scan(dirPath(album)).indexed == 0, "Enabling the policy reread unchanged files");
        for (const auto *file : {&first, &second, &third}) {
            auto view = take(d::CoreStore::open(corePath));
            require(take(view.linkHeads({file->capture.recording, "identified-by", d::LiteralTarget{identifier}})).state
                == d::LinkState::Accepted, "Normal typed capture did not establish its own identifier");
            require(take(view.canonical(d::AliasRelation::SameAs, file->capture.recording)).members.size() == 1,
                "Tag-only holds merged without authority");
        }
        require(mkdirOne(joinPath(dirPath(scratch), "unrelated"s)), "Missing unrelated source root");
        const std::string other(joinPath(scratch, "unrelated"s));
        const auto otherMedia = media(other, "elsewhere.flac"s);
        retag(otherMedia, "Independent", "1", afterCode);
        runtime.scan(dirPath(other), false, false, true);
        require(renamePath(dirPath(other), joinPath(scratch, "detached"s)), "Could not detach unrelated synthetic root");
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
        runtime.scan(dirPath(album));
        require(take(take(d::CoreStore::open(corePath)).canonical(d::AliasRelation::SameAs,
            first.capture.recording)).members.size() == 1, "An untrusted authority grouped the runtime bucket");
        runtime.stop();
    }
    owner = open(path, d::DomainOpen::ExistingPair);
    take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{"trust-fixture", d::SetOriginTrust{imported, d::UserTrust::Grant}, {}}));
    checkBindingCommit(owner, path, dirPath(album), first.capture.recording);
    // The isolated receipt caller deliberately selects the main root. The
    // runtime also knows a configured, disconnected root with a different key.
    take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{"revoke-fixture", d::SetOriginTrust{imported, d::UserTrust::Revoke}, {}}));
    owner.reset();
    {
        ScanRuntime runtime(profile, generation);
        runtime.scan(dirPath(album));
        require(take(take(d::CoreStore::open(corePath)).canonical(d::AliasRelation::SameAs,
            first.capture.recording)).members.size() == 1, "Revoked trust retained the owned grouping");
        setting(runtime, "core.binding.recording-mbid-bucket/1"s, "false"s);
        runtime.stop();
    }
    owner = open(path, d::DomainOpen::ExistingPair);
    take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{"regrant-fixture", d::SetOriginTrust{imported, d::UserTrust::Grant}, {}}));
    owner.reset();
    {
        ScanRuntime runtime(profile, generation);
        require(runtime.scan(dirPath(album)).indexed == 0, "Independent trust admission required new tag reads");
        require(take(take(d::CoreStore::open(corePath)).canonical(d::AliasRelation::SameAs,
            first.capture.recording)).members.size() == 1, "Disabled recording policy applied an automatic group");
        setting(runtime, "core.binding.recording-mbid-bucket/1"s, "true"s);
        runtime.scan(dirPath(album));
        const auto core = take(d::CoreStore::open(corePath));
        const auto group = take(core.canonical(d::AliasRelation::SameAs, first.capture.recording));
        require(group.canonical == derived && group.members.size() == 4,
            "Normal scanner did not commit the complete independently qualified recording bucket");
        const std::array<std::string, 1> namespaces{"musicbrainz-recording"};
        const auto preferred = take(core.preferredIdentifier(first.capture.recording, namespaces, {}));
        require(preferred.canonical == derived && preferred.handle == identifier && preferred.verified, "Normal preferred handle lost authority qualification");
        const auto queries = bindingStatements.load();
        const auto steps = bindingVmSteps.load();
        require(runtime.scan(dirPath(album)).indexed == 0, "An unchanged scan repeated tag reading");
        std::cout << "Stable binding SQL statements " << bindingStatements.load() - queries
            << ", VM steps " << bindingVmSteps.load() - steps << '\n';
        setting(runtime, "core.binding.local-move/1"s, "false"s);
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
    const auto moved = joinPath(album, "moved.flac"s);
    require(renamePath(a, moved), "Could not move private media with the runtime stopped");
    writes.requireQuiet();
    retag(c, "Third", "3", {});
    writes.recordFixtureWrite();
    {
        ScanRuntime runtime(profile, generation);
        runtime.scan(dirPath(album));
        expect(lookup(runtime.caller, localWindow(first, second), {}, {}).decisions, 0,
            rt::SourceReason::Unavailable, "");
        setting(runtime, "core.binding.local-move/1"s, "true"s);
        runtime.scan(dirPath(album));
        const auto other = capture(corePath, dirPath(album), "moved.flac");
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
        const auto other = capture(corePath, dirPath(album), "moved.flac");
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
        require(nt::waitFor([&] {
            const auto core = take(d::CoreStore::open(corePath));
            return take(core.linkHeads(formerSlot)).state == d::LinkState::Inactive;
        }, 5000), "The qualified move did not settle after independent slot withdrawal");
        require(renamePath(moved, a), "Could not return the original synthetic path");
        returned.scan(dirPath(album));
        const auto original = capture(corePath, dirPath(album), "a.flac");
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
    qualifyRestoration(profile, dirPath(dirPath(scratch)), album, generation, path, second, first.capture.recording, playback, bridge,
        [&] { writes.requireQuiet(); });
    qualifyMovedAndRatedBindings(dirPath(dirPath(scratch)));
    std::cout << "Runtime file identifiers, complete bucket, edition-pinned move and original listen qualified\n";
    return 0;
}

int qualifyBindingBacklog()
{
    nt::TempDir scratch;
    require(scratch.isValid() && setEnvVar("MUZAITEN_STATE_ROOT", joinPath(scratch, "profile"s)),
        "Missing isolated backlog profile");
    const auto profile = StoreGeneration::select();
    const auto generation = d::GenerationId::mint();
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    auto owner = open(path, d::DomainOpen::InitializePair);
    owner.reset();
    require(mkdirOne(joinPath(dirPath(scratch), "library"s)), "Missing backlog media root");
    const std::string library(joinPath(scratch, "library"s));
    const auto templateFile = media(dirPath(dirPath(scratch)), "template.flac"s);
    const auto file = [&](int n) { return joinPath(library, std::to_string(n) + ".flac"s); };
    const auto code = [](int n) {
        return std::format("12345678-0000-4000-8000-{:012x}", static_cast<unsigned int>(n));
    };
    const auto append = [&](int n) {
        const auto target = file(n);
        require(copyFile(templateFile, target), "Cannot copy generated backlog media");
        retag(target, "Backlog", "1", code(n));
    };
    const auto identifierState = [&](int n, const std::string &tag) {
        const auto captureId = capture(path.corePath(), dirPath(library), std::to_string(n) + ".flac").capture.recording;
        auto core = take(d::CoreStore::open(path.corePath()));
        return take(core.linkHeads({captureId, "identified-by", d::LiteralTarget{recordingKey(tag)}})).state;
    };
    {
        ScanRuntime seed(profile, generation);
        setting(seed, "core.binding.changeLimit"s, "128"s);
        for (int start = 0; start < 132; start += 12) {
            for (int i = start; i < start + 12; ++i) append(i);
            seed.scan(dirPath(library));
            require(identifierState(start + 11, code(start + 11)) == d::LinkState::Accepted,
                "Small seeding batch did not settle via the selected scanner");
        }
        seed.stop();
    }
    const auto trustedFile = capture(path.corePath(), dirPath(library), "131.flac");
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
    setting(reconcile, "core.binding.changeLimit"s, "64"s);
    append(132);
    retag(file(0), "A changed backlog member", "1", code(2000));
    stamp(file(0), 851000000);
    const auto queries = bindingStatements.load();
    const auto steps = bindingVmSteps.load();
    reconcile.scan(dirPath(library));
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
    setting(reconcile, "core.binding.changeLimit"s, "64"s);
    require(reconcile.scan(dirPath(library)).indexed == 0 && bindingRuns.load() == runs,
        "An unchanged rescan or repeated policy notification minted another binding receipt");
    reconcile.stop();
    return 0;
}

// A scan reads at most 32 MiB of complete files. It knows a larger FLAC file only
// by the checksum of its audio, and so does a move of that file.
int qualifyLargeFileMoves()
{
    nt::TempDir scratch;
    const auto root = joinPath(scratch, "music"s);
    require(scratch.isValid() && mkpath(root) && setEnvVar("MUZAITEN_STATE_ROOT", joinPath(scratch, "profile"s)),
        "Missing private large-file fixture");
    const auto profile = StoreGeneration::select();
    const auto generation = d::GenerationId::mint();
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    const auto &core = path.corePath();
    open(path, d::DomainOpen::InitializePair).reset();

    struct Song { std::string name; int frequency; const char *position; bool rated; Captured first; };
    std::vector<Song> songs{{"plain", 440, "1", false, {}}, {"rated", 660, "2", true, {}}};
    const auto file = [&](const Song &song, int moves) { return song.name + "-" + std::to_string(moves) + ".flac"; };
    for (const auto &song : songs) {
        const auto original = media(root, file(song, 0), song.frequency);
        retag(original, song.name.c_str(), song.position, {});
        TagLib::FileRef tagged(original.c_str(), false);
        auto tags = tagged.file()->properties();
        tags.insert("DATE", TagLib::String("2024"));
        require(tagged.file()->setProperties(tags).isEmpty() && tagged.file()->save(), "Could not date the private audio");
        require(::truncate(original.c_str(), 33 * 1024 * 1024) == 0, "Could not enlarge the private audio");
    }
    const auto proofs = [&](const Captured &held) {
        return coreSql(profile, generation, "SELECT w.whole,p.audio_digest FROM identity i "
            "JOIN ops_binding_content w ON w.file_rid=i.rid LEFT JOIN ops_binding_audio_proof p ON p.file_rid=i.rid "
            "WHERE i.public_id=?1", {held.placement.handle.file});
    };
    {
        ScanRuntime runtime(profile, generation);
        setting(runtime, "core.binding.local-move/1"s, "true"s);
        runtime.scan(root);
        for (auto &song : songs) {
            song.first = capture(core, root, file(song, 0));
            const auto proof = proofs(song.first);
            require(proof.size() == 1 && !proof[0][0] && proof[0][1], "The large file was not known by its audio alone");
            if (song.rated)
                require(rateThroughRuntime(runtime, core, joinPath(root, file(song, 0)), 80).second
                    == d::RatingIntentState::Published, "The large file could not be rated");
        }
        runtime.stop();
    }
    for (int moves = 1; moves <= 2; ++moves) {
        for (const auto &song : songs)
            require(renamePath(joinPath(root, file(song, moves - 1)), joinPath(root, file(song, moves))),
                "Could not move the large file");
        ScanRuntime runtime(profile, generation);
        runtime.scan(root);
        for (const auto &song : songs) {
            const auto moved = joinPath(root, file(song, moves));
            const auto selection = take(take(d::CoreStore::open(core)).ratingSelection(moved));
            require(selection && selection->recording == song.first.capture.recording,
                "The moved large file lost its recording: " + file(song, moves));
            const rt::SourceWindow window{rt::SourceOccurrence{song.name, song.first.capture.recording,
                rt::OccurrenceSource{song.first.placement.handle.file, {}, song.first.capture.track}, song.first.edition}};
            expect(lookup(runtime.caller, window, {}, {}).decisions, 0, rt::SourceReason::LocalAlternative,
                capture(core, root, file(song, moves)).placement.handle.file);
            const auto score = 90 + moves;
            const auto state = rateThroughRuntime(runtime, core, moved, score).second;
            require(state == d::RatingIntentState::Published, "The rating of the moved large file was not settled: "
                + file(song, moves) + " " + std::to_string(static_cast<int>(state)));
            TagLib::FileRef written(moved.c_str());
            require(!written.isNull() && written.properties().value("RATING").toString() == TagLib::String(std::to_string(score)),
                "The rating was not written into the moved large file");
            const auto after = take(take(d::CoreStore::open(core)).ratingSelection(moved));
            require(after && after->recording == song.first.capture.recording,
                "Writing a rating detached the moved large file: " + file(song, moves));
        }
        runtime.stop();
    }
    std::cout << "Large file move qualification passed\n";
    return 0;
}

int qualifyBindingRootCoverage()
{
    nt::TempDir scratch;
    require(scratch.isValid() && setEnvVar("MUZAITEN_STATE_ROOT", joinPath(scratch, "profile"s)),
        "Missing private root coverage profile");
    const auto profile = StoreGeneration::select();
    const auto generation = d::GenerationId::mint();
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    auto owner = open(path, d::DomainOpen::InitializePair);
    owner.reset();
    std::string root(dirPath(scratch));
    require(mkdirOne(joinPath(root, "a"s)) && mkdirOne(joinPath(root, "b"s)), "Missing separate synthetic roots");
    const std::string a(joinPath(root, "a"s)), b(joinPath(root, "b"s));
    retag(media(a, "one.flac"s), "First root", "1", beforeCode);
    retag(media(b, "two.flac"s), "Second root", "1", beforeCode);
    {
        ScanRuntime scanner(profile, generation);
        scanner.scan(dirPath(a));
        scanner.scan(dirPath(b));
        scanner.stop();
    }
    const auto key = recordingKey(beforeCode);
    const auto anchor = m::TypeId::forAuthorityRecord(key).format();
    const auto imported = id("origin");
    const auto first = capture(path.corePath(), dirPath(a), "one.flac").capture.recording;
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
        require(nt::waitFor([&] { return members() == 3; }, 5000),
            "Reopen without a producer did not reconcile two separately scanned roots");
        scanner.stop();
    }
    require(renamePath(joinPath(root, "b"), joinPath(root, "offline")), "Could not detach the same-key source root");
    owner = open(path, d::DomainOpen::ExistingPair);
    take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{
        "root-coverage-revoke", d::SetOriginTrust{imported, d::UserTrust::Revoke}, {}}));
    owner.reset();
    {
        ScanRuntime scanner(profile, generation);
        scanner.scan(dirPath(a));
        require(members() == 3, "An offline member certified a partial recording bucket");
        require(scanner.scan(dirPath(b)).enumerationIncomplete, "A missing member root looked complete");
        require(renamePath(joinPath(root, "offline"), joinPath(root, "b")), "Could not return the same-key root");
        require(scanner.scan(dirPath(b)).indexed == 0 && members() == 1,
            "A verified unchanged root return did not settle the deferred revocation");
        scanner.stop();
    }
    std::cout << "Separate root restart, same-key outage and verified return qualified\n";
    return 0;
}

// Discarding a requested reread leaves the earlier capture current.
void discardedReread(muzaiten::test::ProcessCoordinator &process, const d::HistoryPath &path,
    const std::string &root, const Captured &file)
{
    auto &owner = *process;
    const auto playable = [&] {
        const auto entry = process->sourceIndex()->find(file.capture.recording);
        if (!entry) return false;
        const auto source = std::ranges::find_if(entry->sources,
            [&](const auto &row) { return row.accepted.id == file.placement.handle.file; });
        return source != entry->sources.end()
            && std::get<d::LocalSourceAddress>(source->address).managedPresent == true;
    };
    require(playable(), "The captured file was not playable before the reread");
    const auto scan = take(submit<d::CoreCommandOutcome>(owner, d::CoreCommand{
        "discarded-reread-root", d::BeginFileScan{root}, {}}));
    take(submit<d::CoreCommandOutcome>(owner, d::CoreCommand{"discarded-reread-request",
        d::UpdateFilePlacements{*scan.fileScan, {{file.placement.relativePath, file.placement.handle.version,
            file.placement.signature, true}}}, {}}));
    require(!playable(), "The requested reread did not hold back the file");
    take(submit<d::CoreCommandOutcome>(owner, d::CoreCommand{
        "discarded-reread", d::ClearPendingFileCaptures{}, {}}));
    require(playable(), "Discarding the reread left the unchanged file unavailable");
    process.reset();
    process = open(path, d::DomainOpen::ExistingPair);
    require(playable(), "The discarded reread left the file unavailable after a restart");
}

// Many pending reads are discarded in pages, so that other work reaches the writer.
void discardInPages()
{
    const auto restoreRoot = nt::ScopedEnv::preserve("MUZAITEN_STATE_ROOT");
    nt::TempDir scratch;
    require(scratch.isValid() && setEnvVar("MUZAITEN_STATE_ROOT", joinPath(scratch, "profile"s)),
        "Missing isolated discard profile");
    const auto profile = StoreGeneration::select();
    const auto generation = d::GenerationId::mint();
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    const auto pending = [&] {
        return coreSql(profile, generation,
            "SELECT count(*) FROM ops_file_placement WHERE present=1 AND pending=1").at(0).at(0).value();
    };
    auto owner = open(path, d::DomainOpen::InitializePair);
    const auto scan = take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{
        "discard-root", d::BeginFileScan{"/synthetic/music"}, {}}));
    for (unsigned made = 0; made < 3 * d::maxFilePlacementPage;) {
        ScanFileChanges files;
        for (; files.size() < maxScanFileChanges && made < 3 * d::maxFilePlacementPage; ++made)
            files.push_back({std::to_string(made) + ".flac", {}, ScanFileSignature{1, 1, 0}, false});
        take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{"discard-files-" + std::to_string(made),
            d::UpdateFilePlacements{*scan.fileScan, std::move(files)}, {}}));
    }
    require(pending() == std::to_string(3 * d::maxFilePlacementPage), "The new files were not pending");
    require(take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{"discard-page",
        d::ClearPendingFileCaptures{}, {}})).changed && pending() == std::to_string(2 * d::maxFilePlacementPage),
        "One command did not discard exactly one page");
    owner.reset();

    ScanRuntime runtime(profile, generation);
    std::atomic_int discarded{0};
    runtime.caller.post([&](AppCore &core) {
        core.scanService()->discardPendingFill([&](bool ok, const std::string &) { discarded = ok ? 1 : -1; });
    });
    require(nt::waitFor([&] { return discarded.load() != 0; }, 10000) && discarded.load() == 1 && pending() == "0",
        "The discard did not reach the last page");
    runtime.stop();
}

int qualifyScan()
{
    nt::TempDir scratch;
    require(scratch.isValid() && setEnvVar("MUZAITEN_STATE_ROOT", joinPath(scratch, "profile"s)),
        "Missing isolated scan profile");
    const auto profile = StoreGeneration::select();
    const auto generation = d::GenerationId::mint();
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    const auto &corePath = path.corePath();
    auto owner = open(path, d::DomainOpen::InitializePair);
    require(mkdirOne(joinPath(dirPath(scratch), "album"s)) && mkdirOne(joinPath(dirPath(scratch), "exact"s)), "Missing private audio directories");
    const std::string album(joinPath(scratch, "album"s)), exactDir(joinPath(scratch, "exact"s));
    const auto a = media(album, "a.flac"s), b = media(album, "b�.flac"s);
    const auto seed = media(exactDir, "exact.flac"s);
    retag(a, "Before", "1", beforeCode);
    retag(b, "Second", "2", beforeCode);
    retag(seed, "Exact slot", "1", beforeCode);
    stamp(a, 101000000);
    const auto initialStat = fileSizeOf(a);

    const auto invalidMedia = media(album, "invalid-original.flac"s);
    retag(invalidMedia, "Different raw file", "3", afterCode);
    const auto nativeInvalid = absPath(album) + std::string("/b\xff.flac");
    require(std::rename(invalidMedia.c_str(), nativeInvalid.c_str()) == 0, "Could not create native invalid name");

    const auto root = take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{
        "seed-exact-root", d::BeginFileScan{dirPath(exactDir)}, {}}));
    struct stat st {};
    require(lstat(seed.c_str(), &st) == 0, "Missing exact-slot audio");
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
        record(File, exactFile, {{"locator", text(seed)}}),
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
            && !take(afterFault.currentFileCapture(exactFile)) && take(afterFault.pendingFileRead(seed)),
            "Refused first capture leaked subjects, a current pointer or publication");
    }
    owner.reset();

    legacyScanWrites = 0;
    ScanRuntime run(profile, generation);
    require(nt::waitFor([&] {
        const auto reader = d::CoreStore::open(corePath);
        if (!reader) return false;
        const auto current = reader->currentFileCapture(exactFile);
        return current && *current && (*current)->track.has_value();
    }, 5000), "Startup deferred metadata fill did not capture seeded pending placement");
    run.waitIdle();
    const auto mapped = capture(corePath, dirPath(exactDir), "exact.flac");
    require(mapped.edition == existingEdition && mapped.capture.recording == existingRecording
        && mapped.capture.track == existingTrack, "Exact pre-established edition slot was not reused");
    require(take(take(d::CoreStore::open(corePath)).find(existingEdition))->body == editionBody,
        "Local capture restated or modified an established layout");

    const auto cold = Clock::now();
    require(run.scan(dirPath(album)).enumerated == 3, "Real directory enumeration did not preserve native paths");
    const auto coldMs = ms(Clock::now() - cold);
    const auto one = capture(corePath, dirPath(album), "a.flac");
    const auto two = capture(corePath, dirPath(album), "b\xef\xbf\xbd.flac");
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
        const auto token = take(reader.fileRoot(dirPath(album)));
        const auto invalid = take(reader.filePlacement(token->root, "b\xff.flac"));
        require(invalid && invalid->retry && !invalid->pending && invalid->handle.file != two.placement.handle.file
            && !take(reader.currentFileCapture(invalid->handle.file)), "Invalid UTF-8 name captured its Unicode neighbor");
    }
    require(::unlink(nativeInvalid.c_str()) == 0, "Could not remove synthetic invalid name");
    run.scan(dirPath(album));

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
    const auto stable = run.scan(dirPath(album));
    require(stable.skipped == 2 && stable.indexed == 0 && placementWrites == 0 && capturesWritten == 0,
        "Unchanged warm scan rewrote placements or reread tags");
    std::cout << "isolated unchanged scan ms=" << ms(Clock::now() - warm) << " placement/capture writes=0/0\n";

    const std::string reverse(joinPath(scratch, "reverse"s));
    const auto priority = joinPath(reverse, "priority %_"s);
    require(mkpath(priority), "Could not create priority fixture directory");
    const auto reverseA = joinPath(reverse, "a.flac"s);
    const auto reverseB = joinPath(priority, "b.flac"s);
    require(copyFile(a, reverseA) && copyFile(b, reverseB), "Could not create reverse fixture album");
    require(run.scan(dirPath(reverse), false, false, false, priority).enumerated == 2
        && run.committedPaths == std::vector<std::string>{reverseB, reverseA}, "Priority directory did not fill before its sibling");
    const auto reverseOne = capture(corePath, dirPath(reverse), "a.flac");
    const auto reverseTwo = capture(corePath, dirPath(reverse), "priority %_/b.flac");
    require(reverseOne.edition != reverseTwo.edition && reverseTwo.capture.recording != two.capture.recording
        && reverseOne.edition != mapped.edition, "Reverse order or a matching position equated unrelated slots");

    {
        const auto nativePriority = priority;
        require(chmod(nativePriority.c_str(), 0) == 0, "Could not make private subtree unavailable");
        const auto restore = nt::makeScopeGuard([&] { (void)chmod(nativePriority.c_str(), 0700); });
        require(run.scan(dirPath(reverse)).enumerationIncomplete, "Partial walk counted as complete");
        const auto partial = lookup(run.caller, localWindow(reverseOne, reverseTwo), {}, {}).decisions;
        expect(partial, 0, rt::SourceReason::Original, reverseOne.placement.handle.file);
        expect(partial, 2, rt::SourceReason::Original, reverseTwo.placement.handle.file);
    }

    retag(a, "Edited", "1", beforeCode, false);
    stamp(a, 907000000);
    require(fileSizeOf(a) == initialStat, "Synthetic subsecond retag changed file length");
    require(run.scan(dirPath(album)).indexed == 1, "Same-second edit did not reach foreground capture");
    const auto edited = capture(corePath, dirPath(album), "a.flac");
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
        && tagValues(edited.metadata.tags, "MUSICBRAINZ_TRACKID") == std::vector<std::string>{beforeCode},
        "Current local capture lost a confirmed removal or unchanged identifier");
    require(take(take(d::CoreStore::open(corePath)).find(one.capture.evidence)).has_value(),
        "Retag dropped historical evidence");

    retag(a, "Forced", "1", beforeCode, false);
    stamp(a, 907000000);
    require(run.scan(dirPath(album)).indexed == 1, "Ordinary scan missed the equal-size and mtime retag");
    const auto observed = capture(corePath, dirPath(album), "a.flac");
    require(tagValues(observed.metadata.tags, "TITLE") == std::vector<std::string>{"Forced"}
        && observed.capture.evidence != edited.capture.evidence && observed.capture.recording == one.capture.recording,
        "Ordinary scan failed to refresh the changed file while preserving recording identity");
    require(run.scan(dirPath(album)).indexed == 0, "Unchanged native file observations reread media");
    require(run.scan(dirPath(album), true, false, true).indexed == 2,
        "Enabled-root force request did not reread both files");
    const auto forced = capture(corePath, dirPath(album), "a.flac");
    require(tagValues(forced.metadata.tags, "TITLE") == std::vector<std::string>{"Forced"}
        && forced.capture.recording == one.capture.recording && forced.capture.evidence == observed.capture.evidence,
        "Forced reread of unchanged facts changed their evidence or recording");

    const auto bad = joinPath(scratch, "retag-saved.flac"s);
    require(renamePath(a, bad), "Could not preserve good fixture before rejected read");
    {
        require(writeAllFile(a, "unreadable as audio"),
            "Could not create rejected tag input");
    }
    const auto failedRead = run.scan(dirPath(album));
    require(failedRead.indexed == 0 && failedRead.deferred == 1,
        "Unsuccessful audio read published or lost its retry status");
    const auto retained = capture(corePath, dirPath(album), "a.flac");
    require(retained.capture.evidence == forced.capture.evidence && retained.placement.retry
        && tagValues(retained.metadata.tags, "TITLE") == std::vector<std::string>{"Forced"},
        "Unsuccessful reread changed the current capture");
    rt::SourceAvailability previouslyPlayable;
    previouslyPlayable.localFiles.insert(retained.placement.handle.file);
    expect(lookup(run.caller, window, previouslyPlayable, {}).decisions, 0, rt::SourceReason::Unavailable, "");
    expect(lookup(run.caller, window, {}, {}).decisions, 2, rt::SourceReason::Original, two.placement.handle.file);
    require(removeFile(a) && renamePath(bad, a), "Could not restore good fixture after rejected read");
    require(run.scan(dirPath(album)).indexed == 1, "Restored file did not complete its retry");
    require(capture(corePath, dirPath(album), "a.flac").capture.evidence == forced.capture.evidence,
        "Restoring equal capture facts minted duplicate evidence");
    expect(lookup(run.caller, window, {}, {}).decisions, 0, rt::SourceReason::Original, one.placement.handle.file);

    const auto awayChild = joinPath(scratch, "away-subdirectory"s);
    const auto preservedChild = scanPathWitness((reverseB));
    require(preservedChild && renamePath(priority, awayChild), "Could not move the child directory");
    run.scan(dirPath(reverse));
    require(renamePath(awayChild, priority)
        && scanPathWitness((reverseB)) == preservedChild,
        "Subdirectory round trip changed the contained file");
    require(run.scan(dirPath(reverse)).indexed == 0, "A returning unchanged native file reopened media");
    const auto childReturned = capture(corePath, dirPath(reverse), "priority %_/b.flac");
    require(childReturned.placement.present && childReturned.capture.evidence == reverseTwo.capture.evidence,
        "A returning unchanged file lost its placement or capture");

    const auto nativeA = (a);
    const auto nativeB = (b);
    const auto beforeMove = scanPathWitness(nativeA);
    const auto away = joinPath(scratch, "away.flac"s);
    require(renamePath(a, away), "Could not hide one file");
    run.scan(dirPath(album));
    rt::SourceAvailability syntheticFallback;
    syntheticFallback.localFiles.insert(one.placement.handle.file);
    expect(lookup(run.caller, window, syntheticFallback, {}).decisions, 0, rt::SourceReason::Unavailable, "");
    require(std::get<d::LocalSourceAddress>(selected.decisions[0]->actual->address).managedPresent == true,
        "Later disappearance mutated an earlier source snapshot");
    expect(lookup(run.caller, window, {}, {}).decisions, 2, rt::SourceReason::Original, two.placement.handle.file);
    require(renamePath(away, a), "Could not return unchanged file");
    const auto returnedA = scanPathWitness(nativeA);
    require(run.scan(dirPath(album)).indexed == (beforeMove != returnedA ? 1 : 0)
        && capture(corePath, dirPath(album), "a.flac").capture.evidence == forced.capture.evidence,
        "File return did not requalify exactly the changed native observation");
    expect(lookup(run.caller, window, {}, {}).decisions, 0, rt::SourceReason::Original, one.placement.handle.file);

    const auto beforeEmptyB = scanPathWitness(nativeB);
    const auto awayOther = joinPath(scratch, "away-other.flac"s);
    require(renamePath(a, away) && renamePath(b, awayOther), "Could not empty fixture root");
    sourceWrites = placementWrites = capturesWritten = 0;
    require(run.scan(dirPath(album)).enumerationIncomplete, "Populated empty root counted as complete");
    expect(lookup(run.caller, window, {}, {}).decisions, 0, rt::SourceReason::Unavailable, "");
    require(sourceWrites == 0 && placementWrites == 0 && capturesWritten == 0,
        "An empty root rewrote held sources, placements or captures");
    require(renamePath(away, a) && renamePath(awayOther, b), "Could not restore fixture root contents");
    const auto changedReturns = int(returnedA != scanPathWitness(nativeA)) + int(beforeEmptyB != scanPathWitness(nativeB));
    const auto returned = run.scan(dirPath(album));
    require(returned.indexed == changedReturns && returned.skipped == 2 - changedReturns,
        "Return from empty root did not preserve unchanged files and requalify changed witnesses");

    require(renamePath(joinPath(scratch, "album"), joinPath(scratch, "offline")), "Could not hide entire root");
    require(run.scan(dirPath(album)).enumerationIncomplete, "Unavailable root counted as complete");
    expect(lookup(run.caller, window, {}, {}).decisions, 0, rt::SourceReason::Unavailable, "");
    expect(lookup(run.caller, localWindow(reverseOne, reverseTwo), {}, {}).decisions,
        0, rt::SourceReason::Original, reverseOne.placement.handle.file);
    require(capture(corePath, dirPath(album), "a.flac").placement.present, "Root loss rewrote durable placement");
    require(renamePath(joinPath(scratch, "offline"), joinPath(scratch, "album")), "Could not return album root");
    require(run.scan(dirPath(album), false, true).canceled, "Ordinary runtime cancellation did not stop a scan");
    expect(lookup(run.caller, window, {}, {}).decisions, 0, rt::SourceReason::Unavailable, "");
    struct LegacyProbe { std::ptrdiff_t tracks, configured, rootStamps; };
    const auto legacy = await<Async::Result<LegacyProbe>>([&](auto reply) {
        run.caller.queryValue(run.caller.aliveToken(), [root = album](AppCore &core) {
            const auto fingerprints = core.database()->trackFingerprints();
            LegacyProbe probe{fingerprints ? static_cast<std::ptrdiff_t>(fingerprints->size()) : -1, 0, 0};
            for (const auto &listed : core.database()->scanRoots()) {
                if (listed.path != root) continue;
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
    require(shadow.tracks == 0 && shadow.configured == 1 && legacyScanWrites == 0,
        "Isolated scans wrote through the legacy scan store");
    // The list of source directories is kept there for both storages, with the last scan of each.
    require(shadow.rootStamps == 1, "Isolated scans did not record the last scan of their folder");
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
        require(reopened.scan(dirPath(album)).skipped == 2 && sourceWrites == 0
            && placementWrites == 0 && capturesWritten == 0, "Healthy root returned through the unchanged fast path");
        expect(lookup(reopened.caller, window, {}, {}).decisions, 0, rt::SourceReason::Original, one.placement.handle.file);
        require(rt::decideSources(unavailable, window, {}, {})[0]->reason == rt::SourceReason::Unavailable,
            "Recovery mutated an earlier immutable outage snapshot");
        require(capture(corePath, dirPath(album), "b\xef\xbf\xbd.flac").capture.recording == two.capture.recording,
            "Second local recording identity changed at restart");
        reopened.stop();
    }
    discardInPages();
    owner = open(path, d::DomainOpen::ExistingPair);
    discardedReread(owner, path, dirPath(album), capture(corePath, dirPath(album), "a.flac"));
    owner.reset();
    qualifiesSharing(corePath, forced, dirPath(dirPath(scratch)));
    creditAndSlotCorrections(profile, path, generation, dirPath(dirPath(scratch)));
    owner = open(path, d::DomainOpen::ExistingPair);
    captureRetry(*owner, corePath, dirPath(album), a, capture(corePath, dirPath(album), "a.flac"));
    replayAfterProcessLoss(owner, path, generation, a);
    std::cout << "Threaded isolated scan qualification passed\n";
    return 0;
}

int scannerMigration(char **argv)
{
    require(setEnvVar("MUZAITEN_STATE_ROOT", argv[2]), "Expected a private migration profile");
    const auto profile = StoreGeneration::select();
    const auto generation = take(d::GenerationId::parse(argv[3]));
    const auto core = take(d::CorePath::checked(profile.profile(), generation));
    const auto root = std::string(argv[4]);
    const auto original = capture(core, root, "a.flac");
    const auto oldEvidence = take(take(d::CoreStore::open(core)).find(original.capture.evidence));
    require(oldEvidence.has_value() && original.placement.present, "Missing held schema-9 capture");

    const auto creditRoot = joinPath(parentDir(root), "credits"s);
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
        const auto media = joinPath(creditRoot, "changes.flac"s);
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
    nt::TempDir root;
    require(root.isValid() && setEnvVar("MUZAITEN_STATE_ROOT", dirPath(root)), "Missing private test root");
    const auto profile = StoreGeneration::select();
    const auto &dirs = profile.profile();
    require(dirs.root == dirPath(root) && dirs.data == joinPath(root, "data"s)
        && dirs.state == joinPath(root, "state"s) && dirs.cache == joinPath(root, "cache"s)
        && dirs.config == joinPath(root, "config"s), "Runtime qualification must use isolated state");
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
    referencedAuthorityRecording(*owner, origin);
    listingDisclosure(owner, path, origin, "account-one");
    listingDisclosure(owner, path, origin, "");
    canonicalListingArrival(owner, path, origin);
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
    const std::string rootArea = std::string(scratchPath);
    require(setEnvVar("MUZAITEN_STATE_ROOT", (rootArea + "/profile"s)),
        "Could not set isolated state root for nested-mount regression");
    const auto profile = StoreGeneration::select();
    const auto generation = d::GenerationId::mint();
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    const auto &corePath = path.corePath();
    auto owner = open(path, d::DomainOpen::InitializePair);
    owner.reset();

    const std::string stageRoot = rootArea + "/stage"s;
    const std::string library = rootArea + "/library"s;
    const std::string sameFsMount = library + "/album-samefs"s;
    const std::string sameFsBacking = rootArea + "/backing-samefs"s;
    const std::string albumMount = library + "/album"s;
    const std::string backing = rootArea + "/backing"s;
    const std::string plainAlbum = library + "/plain-album"s;
    const std::string plainSub = plainAlbum + "/sub"s;
    require(mkpath(sameFsMount) && mkpath(sameFsBacking)
        && mkpath(albumMount) && mkpath(backing)
        && mkpath(plainSub)
        && mkdir((stageRoot).c_str(), 0700) == 0,
        "Could not create nested-mount regression directories");

    for (const std::string &mountDir : {sameFsMount, albumMount}) {
        require(writeAllFile(mountDir + "/README.txt"s, "underlying unmounted album stub"),
            "Could not create underlying album/README.txt");
    }

    struct stat underlyingSameFsStat {};
    require(lstat((sameFsMount).c_str(), &underlyingSameFsStat) == 0,
        "Could not stat underlying same-fs mountpoint directory");

    bool sameFsMounted = false;
    bool backingMounted = false;
    bool albumMounted = false;
    const auto cleanupMounts = nt::makeScopeGuard([&] {
        if (sameFsMounted) umount2((sameFsMount).c_str(), 0);
        if (albumMounted) umount2((albumMount).c_str(), 0);
        if (backingMounted) umount2((backing).c_str(), 0);
    });
    require(mount((sameFsBacking).c_str(), (sameFsMount).c_str(),
        nullptr, MS_BIND, nullptr) == 0,
        "Could not bind-mount same-filesystem backing directory onto library/album-samefs");
    sameFsMounted = true;
    require(mount("tmpfs", (backing).c_str(), "tmpfs", 0, nullptr) == 0,
        "Could not mount private tmpfs backing volume for nested-mount regression");
    backingMounted = true;
    require(mount((backing).c_str(), (albumMount).c_str(),
        nullptr, MS_BIND, nullptr) == 0,
        "Could not bind-mount backing volume onto library/album");
    albumMounted = true;

    struct stat libStat {}, sameFsStat {}, sameFsBackingStat {}, albumStat {};
    require(lstat((library).c_str(), &libStat) == 0
        && lstat((sameFsMount).c_str(), &sameFsStat) == 0
        && lstat((sameFsBacking).c_str(), &sameFsBackingStat) == 0
        && lstat((albumMount).c_str(), &albumStat) == 0
        && libStat.st_dev == sameFsStat.st_dev
        && sameFsStat.st_ino == sameFsBackingStat.st_ino
        && sameFsStat.st_ino != underlyingSameFsStat.st_ino
        && libStat.st_dev != albumStat.st_dev,
        "Nested mounts did not establish both same-filesystem and distinct-filesystem bind boundaries");

    const auto makeNestedRated = [&](const std::string &dirPath, const std::string &fileName, const char *title, const char *pos) {
        const auto filePath = media(dirPath, fileName);
        retag(filePath, title, pos, {});
        TagLib::FileRef ref((filePath).c_str(), false);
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
    makeNestedRated(library, "host-sibling.flac"s, "Host Sibling", "9");

    // Control 1: same-filesystem bind mount fixtures (modern, legacy pre-MNT1, and unavailable statx).
    const auto sameFsMatch = makeNestedRated(sameFsMount, "match.flac"s, "SameFs Mount Match", "1");
    const auto sameFsPub = makeNestedRated(sameFsMount, "pub.flac"s, "SameFs Mount Pub", "2");
    const auto legacySameFsMatch = makeNestedRated(sameFsMount, "legacy-match.flac"s, "Legacy SameFs Match", "7");
    const auto legacySameFsPub = makeNestedRated(sameFsMount, "legacy-pub.flac"s, "Legacy SameFs Pub", "8");
    const auto noStatxSameFsMatch = makeNestedRated(sameFsMount, "nostatx-match.flac"s, "NoStatx SameFs Match", "10");
    const auto noStatxSameFsPub = makeNestedRated(sameFsMount, "nostatx-pub.flac"s, "NoStatx SameFs Pub", "11");
    const auto sameFsDelFile = makeNestedRated(sameFsMount, "del-file.flac"s, "SameFs Mount Del File", "3");
    const std::string sameFsSub = sameFsMount + "/sub"s;
    require(mkpath(sameFsSub), "Could not create same-fs nested mount sub-album directory");
    const auto sameFsDelDirTrack = makeNestedRated(sameFsSub, "del-dir.flac"s, "SameFs Mount Del Dir", "4");

    // Control 2: distinct-filesystem (tmpfs) bind mount fixtures.
    const auto nestedMatch = makeNestedRated(albumMount, "match.flac"s, "Nested Mount Match", "1");
    const auto nestedPub = makeNestedRated(albumMount, "pub.flac"s, "Nested Mount Pub", "2");
    const auto delFile = makeNestedRated(albumMount, "del-file.flac"s, "Nested Mount Del File", "3");
    const std::string nestedSub = albumMount + "/sub"s;
    require(mkpath(nestedSub), "Could not create nested mount sub-album directory");
    const auto delDirTrack = makeNestedRated(nestedSub, "del-dir.flac"s, "Nested Mount Del Dir", "4");

    // Control 4: ordinary directories with no bind mount.
    const auto plainDelFile = makeNestedRated(plainAlbum, "plain-del.flac"s, "Plain Del File", "5");
    const auto plainDelDirTrack = makeNestedRated(plainSub, "plain-sub.flac"s, "Plain Del Dir", "6");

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

    const auto stageNoOp = [&](d::DomainCoordinator &writer, const std::string &filePath, std::string &attemptOut) {
        const auto outcome = take(submit<d::CoreCommandOutcome>(writer,
            ratingCommand(corePath, filePath, id("edit"), 85)));
        const auto intentId = outcome.ratingTargets.front().id;
        attemptOut = id("edit");
        take(submit<d::CoreCommandOutcome>(writer, d::CoreCommand{attemptOut,
            d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, intentId, {}}, {}}));
        auto stage = muzaiten::scanner::prepareCoreRatingMirror(corePath, intentId, attemptOut, stageRoot);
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
    std::string sameFsPubDigest, sameFsPubBackupDigest;
    {
        auto writer = open(path, d::DomainOpen::ExistingPair);
        sameFsMatchIntent = stageNoOp(*writer, sameFsMatch, sameFsMatchAttempt);

        const auto pOut = take(submit<d::CoreCommandOutcome>(*writer,
            ratingCommand(corePath, sameFsPub, id("edit"), 87)));
        sameFsPubIntent = pOut.ratingTargets.front().id;
        sameFsPubAttempt = id("edit");
        take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{sameFsPubAttempt,
            d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, sameFsPubIntent, {}}, {}}));
        auto pStage = muzaiten::scanner::prepareCoreRatingMirror(corePath, sameFsPubIntent, sameFsPubAttempt, stageRoot);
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
        sameFsPubBackupRel = relativePathOf(sameFsMount, pubBackup);
        sameFsPubDigest = digest(sameFsPub);
        sameFsPubBackupDigest = digest(pubBackup);

        // Unmount only library/album-samefs: root keeps (dev, ino) AND exposed album keeps same st_dev.
        require(umount2((sameFsMount).c_str(), 0) == 0,
            "Could not unmount same-fs nested album volume");
        sameFsMounted = false;
        struct stat libAfter {}, exposedAfter {};
        require(lstat((library).c_str(), &libAfter) == 0
            && libAfter.st_dev == libStat.st_dev && libAfter.st_ino == libStat.st_ino
            && lstat((sameFsMount).c_str(), &exposedAfter) == 0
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
        const auto backingBackup = joinPath(sameFsBacking, std::string(sameFsPubBackupRel));
        require(pathExists(backingBackup) && digest(backingBackup) == sameFsPubBackupDigest,
            "Deferred same-fs nested-mount recovery disturbed backing side/original");
        runtime.stop();
    }

    // Rebind the exact same-fs backing directory and rescan: both journals must settle cleanly.
    require(mount((sameFsBacking).c_str(), (sameFsMount).c_str(),
        nullptr, MS_BIND, nullptr) == 0,
        "Could not rebind same-fs nested album volume");
    sameFsMounted = true;
    {
        ScanRuntime runtime(profile, generation);
        runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
        runtime.scan(library);
        require(nt::waitFor([&] {
            const auto mRow = queryIntent(sameFsMatchIntent);
            const auto pRow = queryIntent(sameFsPubIntent);
            return mRow.size() == 1 && mRow[0][0] == std::string("11") && mRow[0][1] == std::string("1")
                && pRow.size() == 1 && pRow[0][0] == std::string("12") && pRow[0][1] == std::string("1");
        }, 10000), "Rebound same-fs nested album volume did not settle Matching and Published");
        waitRatingIdle(runtime);
        require(listRatingEditDirs(sameFsMount).empty(),
            "Rebound same-fs nested album Published journal did not retire side/original");
        require(digest(sameFsMatch) == sameFsMatchDigest && digest(sameFsPub) == sameFsPubDigest,
            "Rebound same-fs nested album recovery altered file digests");
        {
            TagLib::FileRef refM((sameFsMatch).c_str(), false);
            TagLib::FileRef refP((sameFsPub).c_str(), false);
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
            library, noStatxSameFsPub,
            static_cast<std::uint64_t>(sameFsStat.st_dev), static_cast<std::uint64_t>(sameFsStat.st_ino),
            zeroMountIdProbe);
        require(!zeroSameFs.has_value(),
            "observeNestedMounts claimed mount-free when statx mount IDs were unavailable on bind mount");
        require(d::RatingPublicationProof::verifyAnchoredParent(
            library, noStatxSameFsPub,
            static_cast<std::uint64_t>(sameFsStat.st_dev), static_cast<std::uint64_t>(sameFsStat.st_ino)),
            "verifyAnchoredParent rejected anchored bind-mount parent when statx mount IDs were unavailable");
        const auto zeroPlain = d::RatingPublicationProof::observeNestedMounts(
            library, plainDelFile, 0, 0, zeroMountIdProbe);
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
            library, noStatxSameFsPub,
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
        std::string legacyPubDigest, legacyPubBackupDigest;
        std::string noStatxPubDigest, noStatxPubBackupDigest;
        {
            auto writer = open(path, d::DomainOpen::ExistingPair);
            const auto stageUnobservedPair = [&](const std::string &matchFile, const std::string &pubFile,
                std::int64_t &matchIntentOut, std::string &matchAttemptOut,
                std::int64_t &pubIntentOut, std::string &pubAttemptOut,
                std::string &backupRelOut, std::string &pubDigestOut, std::string &backupDigestOut) {
                const auto mOut = take(submit<d::CoreCommandOutcome>(*writer,
                    ratingCommand(corePath, matchFile, id("edit"), 85)));
                matchIntentOut = mOut.ratingTargets.front().id;
                matchAttemptOut = id("edit");
                take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{matchAttemptOut,
                    d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, matchIntentOut, {}}, {}}));
                auto mStage = muzaiten::scanner::prepareCoreRatingMirror(corePath, matchIntentOut, matchAttemptOut, stageRoot);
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
                auto pStage = muzaiten::scanner::prepareCoreRatingMirror(corePath, pubIntentOut, pubAttemptOut, stageRoot);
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
                backupRelOut = relativePathOf(sameFsMount, backupPath);
                pubDigestOut = digest(pubFile);
                backupDigestOut = digest(backupPath);
            };

            stageUnobservedPair(legacySameFsMatch, legacySameFsPub,
                legacyMatchIntent, legacyMatchAttempt, legacyPubIntent, legacyPubAttempt,
                legacyPubBackupRel, legacyPubDigest, legacyPubBackupDigest);
            stageUnobservedPair(noStatxSameFsMatch, noStatxSameFsPub,
                noStatxMatchIntent, noStatxMatchAttempt, noStatxPubIntent, noStatxPubAttempt,
                noStatxPubBackupRel, noStatxPubDigest, noStatxPubBackupDigest);

            require(umount2((sameFsMount).c_str(), 0) == 0,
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
            const auto legacyBackup = joinPath(sameFsBacking, std::string(legacyPubBackupRel));
            const auto noStatxBackup = joinPath(sameFsBacking, std::string(noStatxPubBackupRel));
            require(pathExists(legacyBackup) && digest(legacyBackup) == legacyPubBackupDigest
                && pathExists(noStatxBackup) && digest(noStatxBackup) == noStatxPubBackupDigest,
                "Deferred legacy/no-statx same-fs recovery disturbed backing side/original");
            runtime.stop();
        }
        require(mount((sameFsBacking).c_str(), (sameFsMount).c_str(),
            nullptr, MS_BIND, nullptr) == 0,
            "Could not rebind same-fs bind mount for legacy/no-statx regression");
        sameFsMounted = true;
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            runtime.scan(library);
            require(nt::waitFor([&] {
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
            require(listRatingEditDirs(sameFsMount).empty(),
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
    std::string pubDigest, pubBackupDigest;
    {
        auto writer = open(path, d::DomainOpen::ExistingPair);
        matchIntent = stageNoOp(*writer, nestedMatch, matchAttempt);

        const auto pOut = take(submit<d::CoreCommandOutcome>(*writer,
            ratingCommand(corePath, nestedPub, id("edit"), 87)));
        pubIntent = pOut.ratingTargets.front().id;
        pubAttempt = id("edit");
        take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{pubAttempt,
            d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, pubIntent, {}}, {}}));
        auto pStage = muzaiten::scanner::prepareCoreRatingMirror(corePath, pubIntent, pubAttempt, stageRoot);
        require(pStage.has_value(), "Could not prepare nested-mount 87 mirror");
        auto pPub = muzaiten::scanner::RatingFilePublication::prepare(*pStage);
        require(pPub.has_value() && pPub->hasStage(), "Expected staged manifest for nested-mount 87");
        const auto pubBackup = pPub->originalBackupPath();
        take(await<d::CoreResult<void>>([&](auto reply) {
            take(writer->recordRatingJournal(writer->aliveToken(), pStage->claim(), pPub->manifest(), std::move(reply)));
        }));
        require(pPub->publish() == muzaiten::scanner::RatingFilePublication::State::Published,
            "Could not publish nested-mount 87 fixture");
        pubBackupRel = relativePathOf(albumMount, pubBackup);
        pubDigest = digest(nestedPub);
        pubBackupDigest = digest(pubBackup);

        // Unmount only library/album so library keeps its exact (dev, ino) while album switches to libStat.st_dev.
        require(umount2((albumMount).c_str(), 0) == 0,
            "Could not unmount nested album volume");
        albumMounted = false;
        struct stat libAfter {}, albumAfter {};
        require(lstat((library).c_str(), &libAfter) == 0
            && libAfter.st_dev == libStat.st_dev && libAfter.st_ino == libStat.st_ino
            && lstat((albumMount).c_str(), &albumAfter) == 0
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
        const auto backingBackup = joinPath(backing, std::string(pubBackupRel));
        require(pathExists(backingBackup) && digest(backingBackup) == pubBackupDigest,
            "Deferred nested-mount recovery disturbed backing side/original");
        runtime.stop();
    }

    // Remount the exact nested album volume and rescan: both journals must settle cleanly.
    require(mount((backing).c_str(), (albumMount).c_str(),
        nullptr, MS_BIND, nullptr) == 0,
        "Could not remount nested album volume");
    albumMounted = true;
    {
        ScanRuntime runtime(profile, generation);
        runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
        runtime.scan(library);
        require(nt::waitFor([&] {
            const auto mRow = queryIntent(matchIntent);
            const auto pRow = queryIntent(pubIntent);
            return mRow.size() == 1 && mRow[0][0] == std::string("11") && mRow[0][1] == std::string("1")
                && pRow.size() == 1 && pRow[0][0] == std::string("12") && pRow[0][1] == std::string("1");
        }, 10000), "Remounted nested album volume did not settle Matching and Published");
        waitRatingIdle(runtime);
        require(listRatingEditDirs(albumMount).empty(),
            "Remounted nested album Published journal did not retire side/original");
        require(digest(nestedMatch) == matchDigest && digest(nestedPub) == pubDigest,
            "Remounted nested album recovery altered file digests");
        {
            TagLib::FileRef refM((nestedMatch).c_str(), false);
            TagLib::FileRef refP((nestedPub).c_str(), false);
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
            const auto dbPath = joinPath(std::string(profile.profile().data), 
                "generations/"s + std::string(generation.text()) + "/core.sqlite"s);
            sqlite3 *raw = nullptr;
            require(sqlite3_open_v2((dbPath).c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK,
                "Cannot open Core SQLite to verify MNT1 count=0 manifest");
            const auto closeRaw = nt::makeScopeGuard([&] { sqlite3_close(raw); });
            sqlite3_stmt *stmt = nullptr;
            require(sqlite3_prepare_v2(raw, "SELECT manifest FROM ops_rating_publication WHERE intent=?1", -1, &stmt, nullptr) == SQLITE_OK,
                sqlite3_errmsg(raw));
            const auto fin = nt::makeScopeGuard([&] { sqlite3_finalize(stmt); });
            require(sqlite3_bind_int64(stmt, 1, intentId) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW,
                "Missing stored manifest for mount-free control");
            const auto *blob = static_cast<const char *>(sqlite3_column_blob(stmt, 0));
            const int blobLen = sqlite3_column_bytes(stmt, 0);
            const std::string bytes(blob, blobLen);
            const std::string expectedTail("MNT1\0\0\0\0", 8);
            require(bytes.ends_with(expectedTail),
                "Positively observed mount-free manifest did not serialize MNT1 with count = 0");
            auto restored = d::RatingPublicationProof::restore(bytes);
            require(restored.has_value() && restored->nestedMountsObserved && restored->nestedMounts.empty(),
                "Positively observed mount-free manifest did not restore nestedMountsObserved == true");
            restored->retired = true;
            const std::string retiredBytes = restored->manifest();
            const auto restoredRetired = d::RatingPublicationProof::restore(retiredBytes);
            require(retiredBytes.ends_with(expectedTail)
                && restoredRetired.has_value()
                && restoredRetired->retired && restoredRetired->nestedMountsObserved && restoredRetired->nestedMounts.empty(),
                "Retired mount-free manifest lost MNT1 count = 0 marker");
            std::string badTrailing = bytes;
            badTrailing.push_back('\0');
            require(!d::RatingPublicationProof::restore(badTrailing).has_value(),
                "Manifest restore accepted trailing bytes after MNT1 count = 0");
            std::string badMagic = bytes;
            badMagic[badMagic.size() - 8] = 'X';
            require(!d::RatingPublicationProof::restore(badMagic).has_value(),
                "Manifest restore accepted invalid MNT1 extension magic");
        };
        checkMountFreeManifest(plainDelFileIntent);
        checkMountFreeManifest(plainDelDirIntent);

        require(removeFile(sameFsDelFile) && removeRecursively(sameFsSub)
            && removeFile(delFile) && removeRecursively(nestedSub)
            && removeFile(plainDelFile) && removeRecursively(plainSub),
            "Could not delete control files and subdirectories on mounted volumes and plain root");
    }
    {
        ScanRuntime runtime(profile, generation);
        runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
        require(nt::waitFor([&] {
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
        const std::string coveredAlbum = library + "/plain-covered"s;
        const std::string coverSource = rootArea + "/unrelated-samefs-cover"s;
        require(mkpath(coveredAlbum) && mkpath(coverSource),
            "Could not create directories for post-preparation covering bind-mount regression");
        {
            require(writeAllFile(coverSource + "/README.txt"s, "unrelated same-fs cover"),
                "Could not write cover README.txt");
        }
        const auto covMatch = makeNestedRated(coveredAlbum, "cov-match.flac"s, "Covered Match", "1");
        const auto covPub = makeNestedRated(coveredAlbum, "cov-pub.flac"s, "Covered Pub", "2");
        const auto covMatchDigest = digest(covMatch);
        {
            ScanRuntime runtime(profile, generation);
            runtime.scan(library);
            runtime.stop();
        }
        std::int64_t covMatchIntent = 0, covPubIntent = 0;
        std::string covMatchAttempt, covPubAttempt;
        std::string covPubDigest, covPubBackupDigest;
        std::string covMatchManifest;
        std::string covPubManifest;
        std::string covPubBackupPath;
        {
            auto writer = open(path, d::DomainOpen::ExistingPair);
            covMatchIntent = stageNoOp(*writer, covMatch, covMatchAttempt);

            const auto pOut = take(submit<d::CoreCommandOutcome>(*writer,
                ratingCommand(corePath, covPub, id("edit"), 87)));
            covPubIntent = pOut.ratingTargets.front().id;
            covPubAttempt = id("edit");
            take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{covPubAttempt,
                d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, covPubIntent, {}}, {}}));
            auto pStage = muzaiten::scanner::prepareCoreRatingMirror(corePath, covPubIntent, covPubAttempt, stageRoot);
            require(pStage.has_value(), "Could not prepare post-prep-cover 87 mirror");
            auto pPub = muzaiten::scanner::RatingFilePublication::prepare(*pStage);
            require(pPub.has_value() && pPub->hasStage(), "Expected staged manifest for post-prep-cover 87");
            covPubManifest = pPub->manifest();
            const auto restoredCovPub = d::RatingPublicationProof::restore(covPubManifest);
            require(restoredCovPub.has_value() && restoredCovPub->nestedMountsObserved
                && restoredCovPub->nestedMounts.empty(),
                "Expected MNT1 count=0 manifest on ordinary album before covering bind mount");
            covPubBackupPath = std::string(pPub->originalBackupPath().c_str());
            take(await<d::CoreResult<void>>([&](auto reply) {
                take(writer->recordRatingJournal(writer->aliveToken(), pStage->claim(), covPubManifest, std::move(reply)));
            }));
            require(pPub->publish() == muzaiten::scanner::RatingFilePublication::State::Published,
                "Could not publish post-prep-cover 87 fixture");
            covPubDigest = digest(covPub);
            covPubBackupDigest = digest(covPubBackupPath);
        }
        {
            const auto dbPath = joinPath(std::string(profile.profile().data), 
                "generations/"s + std::string(generation.text()) + "/core.sqlite"s);
            sqlite3 *raw = nullptr;
            require(sqlite3_open_v2((dbPath).c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK,
                "Cannot open Core SQLite to inspect covering-mount manifest");
            const auto closeRaw = nt::makeScopeGuard([&] { sqlite3_close(raw); });
            sqlite3_stmt *stmt = nullptr;
            require(sqlite3_prepare_v2(raw, "SELECT manifest FROM ops_rating_publication WHERE intent=?1", -1, &stmt, nullptr) == SQLITE_OK,
                sqlite3_errmsg(raw));
            const auto fin = nt::makeScopeGuard([&] { sqlite3_finalize(stmt); });
            require(sqlite3_bind_int64(stmt, 1, covMatchIntent) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW,
                "Missing stored manifest for post-prep-cover 85");
            covMatchManifest = std::string(static_cast<const char *>(sqlite3_column_blob(stmt, 0)),
                sqlite3_column_bytes(stmt, 0));
            const std::string expectedTail("MNT1\0\0\0\0", 8);
            require(covMatchManifest.ends_with(expectedTail)
                && covPubManifest.ends_with(expectedTail),
                "Ordinary album manifests did not carry MNT1 count=0 before covering bind mount");
        }

        bool coverMounted = false;
        const auto unmountCover = nt::makeScopeGuard([&] {
            if (coverMounted) umount2((coveredAlbum).c_str(), 0);
        });
        require(mount((coverSource).c_str(), (coveredAlbum).c_str(),
            nullptr, MS_BIND, nullptr) == 0,
            "Could not place same-filesystem bind mount over ordinary album after preparation");
        coverMounted = true;
        {
            struct stat libNow {}, covNow {};
            require(lstat((library).c_str(), &libNow) == 0
                && libNow.st_dev == libStat.st_dev && libNow.st_ino == libStat.st_ino
                && lstat((coveredAlbum).c_str(), &covNow) == 0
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
                && !restoredCovMatch->scanRootReachable(library,
                    std::to_string(libStat.st_dev), std::to_string(libStat.st_ino))
                && !restoredCovMatch->scanRootReachable(library,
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
        require(umount2((coveredAlbum).c_str(), 0) == 0,
            "Could not unmount covering same-filesystem bind mount");
        coverMounted = false;
        require(pathExists(covPubBackupPath) && digest(covPubBackupPath) == covPubBackupDigest,
            "Deferred covering-mount recovery disturbed underlying side/original");
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            runtime.scan(library);
            require(nt::waitFor([&] {
                const auto mRow = queryIntent(covMatchIntent);
                const auto pRow = queryIntent(covPubIntent);
                return mRow.size() == 1 && mRow[0][0] == std::string("11") && mRow[0][1] == std::string("1")
                    && pRow.size() == 1 && pRow[0][0] == std::string("12") && pRow[0][1] == std::string("1");
            }, 10000), "Unmounting covering bind mount did not settle Matching (11, 1) and Published (12, 1)");
            waitRatingIdle(runtime);
            require(listRatingEditDirs(coveredAlbum).empty(),
                "Recovered album after unmounting covering bind mount did not retire side/original");
            require(digest(covMatch) == covMatchDigest && digest(covPub) == covPubDigest,
                "Recovered album after unmounting covering bind mount altered file digests");
            TagLib::FileRef refM((covMatch).c_str(), false);
            TagLib::FileRef refP((covPub).c_str(), false);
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
        const std::string fileBackingDir = rootArea + "/file-mount-backing"s;
        require(mkpath(fileBackingDir), "Could not create file-mount backing dir");
        const std::string backingFlac = makeNestedRated(fileBackingDir, "source.flac"s, "File Bind Mount", "1");
        const std::string fileMountTarget = library + "/rated-file-mount.flac"s;
        {
            require(writeAllFile(fileMountTarget, ""),
                "Could not create empty underlying file mount target");
        }
        struct stat underlyingFileStat {}, backingFileStat {};
        require(lstat((fileMountTarget).c_str(), &underlyingFileStat) == 0
            && lstat((backingFlac).c_str(), &backingFileStat) == 0
            && backingFileStat.st_dev == libStat.st_dev
            && backingFileStat.st_ino != underlyingFileStat.st_ino,
            "File bind-mount fixture did not sit on same filesystem with distinct inode");

        bool fileMounted = false;
        const auto unmountFile = nt::makeScopeGuard([&] {
            if (fileMounted) umount2((fileMountTarget).c_str(), 0);
        });
        require(mount((backingFlac).c_str(), (fileMountTarget).c_str(),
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
            auto mStage = muzaiten::scanner::prepareCoreRatingMirror(corePath, fileMountIntent, fileMountAttempt, stageRoot);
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
            require(umount2((fileMountTarget).c_str(), 0) == 0,
                "Could not unmount file bind mount");
            fileMounted = false;
            struct stat exposedFileStat {};
            require(lstat((fileMountTarget).c_str(), &exposedFileStat) == 0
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
            require(!legacyProof->scanRootReachable(library,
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
        require(mount((backingFlac).c_str(), (fileMountTarget).c_str(),
            nullptr, MS_BIND, nullptr) == 0,
            "Could not rebind file bind mount");
        fileMounted = true;
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            runtime.scan(library);
            require(nt::waitFor([&] {
                const auto row = queryIntent(fileMountIntent);
                return row.size() == 1 && row[0][0] == std::string("11") && row[0][1] == std::string("1");
            }, 10000), "Rebound file bind mount did not settle Matching (11, 1)");
            waitRatingIdle(runtime);
            require(digest(fileMountTarget) == fileMountDigest,
                "Rebound file bind mount altered file digest");
            TagLib::FileRef ref((fileMountTarget).c_str(), false);
            require(!ref.isNull() && ref.file()->properties().value("RATING") == TagLib::StringList("85"),
                "Rebound file bind mount did not preserve RATING 85");
            runtime.stop();
        }
        require(umount2((fileMountTarget).c_str(), 0) == 0,
            "Could not clean up file bind mount after settlement");
        fileMounted = false;
    }

    // Exercise Control 7: direct-child statx completeness and deletion/cover controls.
    // When statx supplies no mount IDs, MNT1 must be omitted for direct children;
    // with working statx, MNT1 count=0 is recorded, ordinary deletion settles
    // ExternalConflict (15, 1), and a new post-preparation file bind mount defers (0, 0).
    {
        const std::string directPlain = makeNestedRated(library, "direct-plain.flac"s, "Direct Plain", "1");
        const std::string directNoStatx = makeNestedRated(library, "direct-nostatx.flac"s, "Direct NoStatx", "2");
        const std::string directCovered = makeNestedRated(library, "direct-covered.flac"s, "Direct Covered", "3");
        const std::string coverFileSrc = rootArea + "/direct-cover-src.flac"s;
        {
            require(writeAllFile(coverFileSrc, ""),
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
        require(!d::RatingPublicationProof::observeNestedMounts(library, directPlain,
                static_cast<std::uint64_t>(libStat.st_dev), static_cast<std::uint64_t>(libStat.st_ino),
                zeroMountIdProbe).has_value(),
            "observeNestedMounts claimed mount-free on direct child when statx returned zero mount IDs");
        require(!d::RatingPublicationProof::observeNestedMounts(library, directPlain,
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
            auto nsStage = muzaiten::scanner::prepareCoreRatingMirror(corePath, nsIntent, nsAttempt, stageRoot);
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
                const auto dbPath = joinPath(std::string(profile.profile().data), 
                    "generations/"s + std::string(generation.text()) + "/core.sqlite"s);
                sqlite3 *raw = nullptr;
                require(sqlite3_open_v2((dbPath).c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK,
                    "Cannot open Core SQLite to verify direct-child MNT1 count=0");
                const auto closeRaw = nt::makeScopeGuard([&] { sqlite3_close(raw); });
                sqlite3_stmt *stmt = nullptr;
                require(sqlite3_prepare_v2(raw, "SELECT manifest FROM ops_rating_publication WHERE intent=?1", -1, &stmt, nullptr) == SQLITE_OK,
                    sqlite3_errmsg(raw));
                const auto fin = nt::makeScopeGuard([&] { sqlite3_finalize(stmt); });
                require(sqlite3_bind_int64(stmt, 1, intentId) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW,
                    "Missing stored manifest for direct-child control");
                const std::string bytes(static_cast<const char *>(sqlite3_column_blob(stmt, 0)),
                    sqlite3_column_bytes(stmt, 0));
                const std::string expectedTail("MNT1\0\0\0\0", 8);
                const auto restored = d::RatingPublicationProof::restore(bytes);
                require(bytes.ends_with(expectedTail) && restored.has_value()
                    && restored->nestedMountsObserved && restored->nestedMounts.empty(),
                    "Working-statx direct child did not serialize MNT1 count=0");
            };
            checkDirectMntZero(directPlainIntent);
            checkDirectMntZero(directCoveredIntent);

            require(removeFile(directPlain), "Could not delete direct-plain.flac control");
        }

        bool directCoverMounted = false;
        const auto unmountDirectCover = nt::makeScopeGuard([&] {
            if (directCoverMounted) umount2((directCovered).c_str(), 0);
        });
        require(mount((coverFileSrc).c_str(), (directCovered).c_str(),
            nullptr, MS_BIND, nullptr) == 0,
            "Could not place new file bind mount over direct-covered.flac after preparation");
        directCoverMounted = true;
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            require(nt::waitFor([&] {
                const auto row = queryIntent(directPlainIntent);
                return row.size() == 1 && row[0][0] == std::string("15") && row[0][1] == std::string("1");
            }, 10000), "Ordinary direct-child deletion with MNT1 count=0 did not settle ExternalConflict (15, 1)");
            waitRatingIdle(runtime);
            const auto covRow = queryIntent(directCoveredIntent);
            require(covRow.size() == 1 && covRow[0][0] == std::string("0") && covRow[0][1] == std::string("0"),
                "Worker recovery finalized ExternalConflict under a newly placed direct-child file bind mount");
            runtime.stop();
        }
        require(umount2((directCovered).c_str(), 0) == 0,
            "Could not unmount direct-child covering file bind mount");
        directCoverMounted = false;
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            runtime.scan(library);
            require(nt::waitFor([&] {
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
        const std::string reorgRoot = rootArea + "/reorg-leaf-mount-root"s;
        const std::string reorgOld = rootArea + "/reorg-leaf-mount-old"s;
        const std::string reorgAlbum = reorgRoot + "/album"s;
        const std::string emptyCoverSrc = rootArea + "/reorg-empty-cover.flac"s;
        require(mkpath(reorgAlbum), "Could not create reorganized-root file-mount directory");
        {
            require(writeAllFile(emptyCoverSrc, ""),
                "Could not create empty regular file for reorganized-root cover mount");
        }
        const auto reorgMatch = makeNestedRated(reorgAlbum, "match.flac"s, "Reorg Leaf Match", "1");
        const auto reorgPub = makeNestedRated(reorgAlbum, "pub.flac"s, "Reorg Leaf Pub", "2");
        const auto reorgMatchDigest = digest(reorgMatch);
        struct stat origRootStat {}, origAlbumStat {};
        require(lstat((reorgRoot).c_str(), &origRootStat) == 0
            && lstat((reorgAlbum).c_str(), &origAlbumStat) == 0,
            "Could not stat initial reorganized-root fixtures");
        {
            ScanRuntime runtime(profile, generation);
            runtime.scan(reorgRoot);
            runtime.stop();
        }
        std::int64_t reorgMatchIntent = 0, reorgPubIntent = 0;
        std::string reorgMatchAttempt, reorgPubAttempt;
        std::string reorgPubDigest, reorgPubBackupDigest, reorgMatchManifest;
        std::string reorgPubManifest;
        std::string reorgPubBackupPath;
        {
            auto writer = open(path, d::DomainOpen::ExistingPair);
            reorgMatchIntent = stageNoOp(*writer, reorgMatch, reorgMatchAttempt);

            const auto pOut = take(submit<d::CoreCommandOutcome>(*writer,
                ratingCommand(corePath, reorgPub, id("edit"), 87)));
            reorgPubIntent = pOut.ratingTargets.front().id;
            reorgPubAttempt = id("edit");
            take(submit<d::CoreCommandOutcome>(*writer, d::CoreCommand{reorgPubAttempt,
                d::ChangeRatingIntent{d::ChangeRatingIntent::Action::Claim, reorgPubIntent, {}}, {}}));
            auto pStage = muzaiten::scanner::prepareCoreRatingMirror(corePath, reorgPubIntent, reorgPubAttempt, stageRoot);
            require(pStage.has_value(), "Could not prepare reorganized-root 87 mirror");
            auto pPub = muzaiten::scanner::RatingFilePublication::prepare(*pStage);
            require(pPub.has_value() && pPub->hasStage(), "Expected staged manifest for reorganized-root 87");
            reorgPubManifest = pPub->manifest();
            reorgPubBackupPath = std::string(pPub->originalBackupPath().c_str());
            take(await<d::CoreResult<void>>([&](auto reply) {
                take(writer->recordRatingJournal(writer->aliveToken(), pStage->claim(), reorgPubManifest, std::move(reply)));
            }));
            require(pPub->publish() == muzaiten::scanner::RatingFilePublication::State::Published,
                "Could not publish reorganized-root 87 fixture");
            reorgPubDigest = digest(reorgPub);
            reorgPubBackupDigest = digest(reorgPubBackupPath);
        }
        {
            const auto dbPath = joinPath(std::string(profile.profile().data), 
                "generations/"s + std::string(generation.text()) + "/core.sqlite"s);
            sqlite3 *raw = nullptr;
            require(sqlite3_open_v2((dbPath).c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK,
                "Cannot open Core SQLite for reorganized-root manifest check");
            const auto closeRaw = nt::makeScopeGuard([&] { sqlite3_close(raw); });
            sqlite3_stmt *stmt = nullptr;
            require(sqlite3_prepare_v2(raw, "SELECT manifest FROM ops_rating_publication WHERE intent=?1", -1, &stmt, nullptr) == SQLITE_OK,
                sqlite3_errmsg(raw));
            const auto fin = nt::makeScopeGuard([&] { sqlite3_finalize(stmt); });
            require(sqlite3_bind_int64(stmt, 1, reorgMatchIntent) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW,
                "Missing stored manifest for reorganized-root 85");
            reorgMatchManifest = std::string(static_cast<const char *>(sqlite3_column_blob(stmt, 0)),
                sqlite3_column_bytes(stmt, 0));
            const std::string expectedTail("MNT1\0\0\0\0", 8);
            require(reorgMatchManifest.ends_with(expectedTail)
                && reorgPubManifest.ends_with(expectedTail),
                "Expected MNT1 count=0 manifests before root reorganization");
        }

        // Replace reorgRoot with a brand-new directory and move original album into it.
        require(renamePath(reorgRoot, reorgOld)
            && mkdirOne(reorgRoot)
            && renamePath(reorgOld + "/album"s, reorgAlbum),
            "Could not reorganize root while preserving album inode");
        struct stat newRootStat {}, movedAlbumStat {};
        require(lstat((reorgRoot).c_str(), &newRootStat) == 0
            && lstat((reorgAlbum).c_str(), &movedAlbumStat) == 0
            && newRootStat.st_ino != origRootStat.st_ino
            && movedAlbumStat.st_dev == origAlbumStat.st_dev
            && movedAlbumStat.st_ino == origAlbumStat.st_ino,
            "Root reorganization did not replace root inode while preserving album inode");

        bool reorgMatchMounted = false, reorgPubMounted = false;
        const auto unmountReorg = nt::makeScopeGuard([&] {
            if (reorgMatchMounted) umount2((reorgMatch).c_str(), 0);
            if (reorgPubMounted) umount2((reorgPub).c_str(), 0);
        });
        require(mount((emptyCoverSrc).c_str(), (reorgMatch).c_str(),
            nullptr, MS_BIND, nullptr) == 0
            && mount((emptyCoverSrc).c_str(), (reorgPub).c_str(),
                nullptr, MS_BIND, nullptr) == 0,
            "Could not bind-mount empty file over album tracks under reorganized root");
        reorgMatchMounted = true;
        reorgPubMounted = true;

        {
            const auto proofM = d::RatingPublicationProof::restore(reorgMatchManifest);
            const auto proofP = d::RatingPublicationProof::restore(reorgPubManifest);
            require(proofM.has_value() && proofP.has_value()
                && !proofM->scanRootReachable(reorgRoot,
                    std::to_string(origRootStat.st_dev), std::to_string(origRootStat.st_ino))
                && !proofP->scanRootReachable(reorgRoot,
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
        require(umount2((reorgMatch).c_str(), 0) == 0
            && umount2((reorgPub).c_str(), 0) == 0,
            "Could not unmount file bind mounts under reorganized root");
        reorgMatchMounted = false;
        reorgPubMounted = false;
        require(pathExists(reorgPubBackupPath) && digest(reorgPubBackupPath) == reorgPubBackupDigest,
            "Deferred reorganized-root recovery disturbed side/original");
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            runtime.scan(reorgRoot);
            require(nt::waitFor([&] {
                const auto mRow = queryIntent(reorgMatchIntent);
                const auto pRow = queryIntent(reorgPubIntent);
                return mRow.size() == 1 && mRow[0][0] == std::string("11") && mRow[0][1] == std::string("1")
                    && pRow.size() == 1 && pRow[0][0] == std::string("12") && pRow[0][1] == std::string("1");
            }, 10000), "Unmounting reorganized-root file bind mounts did not settle Matching (11, 1) and Published (12, 1)");
            waitRatingIdle(runtime);
            require(listRatingEditDirs(reorgAlbum).empty(),
                "Recovered reorganized-root Published journal did not retire side/original");
            require(digest(reorgMatch) == reorgMatchDigest && digest(reorgPub) == reorgPubDigest,
                "Recovered reorganized-root files altered digests");
            TagLib::FileRef refM((reorgMatch).c_str(), false);
            TagLib::FileRef refP((reorgPub).c_str(), false);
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
        const std::string backingDir = rootArea + "/playable-over-playable-backing"s;
        require(mkpath(backingDir), "Could not create playable-over-playable backing dir");
        const std::string flacA1 = makeNestedRated(backingDir, "a-legacy.flac"s, "Bind Source Legacy", "1");
        const std::string flacA2 = makeNestedRated(backingDir, "a-nostatx.flac"s, "Bind Source NoStatx", "2");
        const std::string targetLegacy = makeNestedRated(library, "unobs-legacy-playable.flac"s, "Underlying B1", "3");
        const std::string targetNoStatx = makeNestedRated(library, "unobs-nostatx-playable.flac"s, "Underlying B2", "4");
        const std::string unobsDelTarget = makeNestedRated(library, "unobs-direct-del.flac"s, "Unobs Direct Del", "5");
        const std::string obsReplTarget = makeNestedRated(library, "obs-direct-repl.flac"s, "Obs Direct Repl", "6");
        const std::string obsReplSource = makeNestedRated(backingDir, "obs-repl-new.flac"s, "Obs Repl New", "7");

        struct stat b1Stat {}, b2Stat {};
        require(lstat((targetLegacy).c_str(), &b1Stat) == 0
            && lstat((targetNoStatx).c_str(), &b2Stat) == 0,
            "Could not stat underlying playable FLAC mount targets");
        bool legMounted = false, nsMounted = false;
        const auto unmountPlayable = nt::makeScopeGuard([&] {
            if (legMounted) umount2((targetLegacy).c_str(), 0);
            if (nsMounted) umount2((targetNoStatx).c_str(), 0);
        });
        require(mount((flacA1).c_str(), (targetLegacy).c_str(),
            nullptr, MS_BIND, nullptr) == 0
            && mount((flacA2).c_str(), (targetNoStatx).c_str(),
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
                auto stage = muzaiten::scanner::prepareCoreRatingMirror(corePath, legIntent, legAttempt, stageRoot);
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
                auto stage = muzaiten::scanner::prepareCoreRatingMirror(corePath, nsIntent, nsAttempt, stageRoot);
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
                auto stage = muzaiten::scanner::prepareCoreRatingMirror(corePath, unobsDelIntent, unobsDelAttempt, stageRoot);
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
            require(umount2((targetLegacy).c_str(), 0) == 0
                && umount2((targetNoStatx).c_str(), 0) == 0,
                "Could not unmount playable-over-playable file bind mounts");
            legMounted = false;
            nsMounted = false;
            struct stat exp1 {}, exp2 {};
            require(lstat((targetLegacy).c_str(), &exp1) == 0 && exp1.st_ino == b1Stat.st_ino
                && lstat((targetNoStatx).c_str(), &exp2) == 0 && exp2.st_ino == b2Stat.st_ino,
                "Unmounting playable file bind mounts did not expose underlying playable FLACs");
            {
                const int fd1 = ::open((targetLegacy).c_str(), O_RDONLY | O_CLOEXEC);
                const int fd2 = ::open((targetNoStatx).c_str(), O_RDONLY | O_CLOEXEC);
                const auto closeBoth = nt::makeScopeGuard([&] { if (fd1 >= 0) close(fd1); if (fd2 >= 0) close(fd2); });
                require(fd1 >= 0 && fd2 >= 0
                    && d::RatingPublicationProof::hasDecodableAudioFrame(fd1, "b1.flac")
                    && d::RatingPublicationProof::hasDecodableAudioFrame(fd2, "b2.flac"),
                    "Exposed underlying FLACs were not decodable");
            }
            require(removeFile(unobsDelTarget)
                && std::rename((obsReplSource).c_str(),
                    (obsReplTarget).c_str()) == 0,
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
            require(nt::waitFor([&] {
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
        require(mount((flacA1).c_str(), (targetLegacy).c_str(),
            nullptr, MS_BIND, nullptr) == 0
            && mount((flacA2).c_str(), (targetNoStatx).c_str(),
                nullptr, MS_BIND, nullptr) == 0,
            "Could not rebind playable FLAC A over FLAC B");
        legMounted = true;
        nsMounted = true;
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            runtime.scan(library);
            require(nt::waitFor([&] {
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
        require(umount2((targetLegacy).c_str(), 0) == 0
            && umount2((targetNoStatx).c_str(), 0) == 0,
            "Could not clean up playable-over-playable file bind mounts");
        legMounted = false;
        nsMounted = false;
    }

    // Exercise Control 10: confirmed-sibling fallback with cleared target root
    // identity and removed ops_binding_root must fail closed when recovery lacks
    // statx mount IDs and a same-FS covering bind mount hides the album (or leaf
    // file), then settle cleanly once unmounted.
    {
        const std::string sibAlbum = library + "/sibling-fallback-album"s;
        const std::string sibCoverDir = rootArea + "/sibling-fallback-cover"s;
        const std::string sibLeafCoverFile = rootArea + "/sibling-leaf-cover.flac"s;
        require(mkpath(sibAlbum) && mkpath(sibCoverDir),
            "Could not create sibling-fallback regression directories");
        {
            require(writeAllFile(sibCoverDir + "/README.txt"s, "same-fs cover readme"),
                "Could not write sibling-fallback cover README.txt");
            require(writeAllFile(sibLeafCoverFile, ""),
                "Could not create sibling-fallback leaf cover file");
        }
        const std::string sibTrack = makeNestedRated(sibAlbum, "rated.flac"s, "Sibling Fallback Track", "1");
        const auto sibTrackDigest = digest(sibTrack);
        {
            ScanRuntime runtime(profile, generation);
            runtime.scan(library);
            runtime.stop();
        }
        std::int64_t sibIntent = 0;
        std::string sibAttempt;
        std::string sibManifest;
        {
            auto writer = open(path, d::DomainOpen::ExistingPair);
            sibIntent = stageNoOp(*writer, sibTrack, sibAttempt);
        }
        {
            const auto dbPath = joinPath(std::string(profile.profile().data), 
                "generations/"s + std::string(generation.text()) + "/core.sqlite"s);
            sqlite3 *raw = nullptr;
            require(sqlite3_open_v2((dbPath).c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK,
                "Cannot open Core SQLite to construct partial historical sibling-fallback state");
            const auto closeRaw = nt::makeScopeGuard([&] { sqlite3_close(raw); });
            sqlite3_stmt *stmt = nullptr;
            require(sqlite3_prepare_v2(raw, "SELECT manifest FROM ops_rating_publication WHERE intent=?1", -1, &stmt, nullptr) == SQLITE_OK,
                sqlite3_errmsg(raw));
            const auto fin = nt::makeScopeGuard([&] { sqlite3_finalize(stmt); });
            require(sqlite3_bind_int64(stmt, 1, sibIntent) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW,
                "Missing stored manifest for sibling-fallback fixture");
            sibManifest = std::string(static_cast<const char *>(sqlite3_column_blob(stmt, 0)),
                sqlite3_column_bytes(stmt, 0));
            const std::string expectedTail("MNT1\0\0\0\0", 8);
            require(sibManifest.ends_with(expectedTail),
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
                    + library + "')");
        }

        // First verify leaf-level missing-mount-ID check when album itself is uncovered but file is bind-mounted.
        {
            bool leafMounted = false;
            const auto unmountLeaf = nt::makeScopeGuard([&] {
                if (leafMounted) umount2((sibTrack).c_str(), 0);
            });
            require(mount((sibLeafCoverFile).c_str(), (sibTrack).c_str(),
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
                && !restored->scanRootReachable(library, "", "", confirmed, zeroProbe),
                "Sibling confirmation accepted a leaf file bind mount when recovery lacked statx mount IDs");
            require(umount2((sibTrack).c_str(), 0) == 0,
                "Could not unmount sibling-fallback leaf cover");
            leafMounted = false;
        }

        // Cover sibling-fallback-album with a same-filesystem README-only bind mount.
        bool sibCoverMounted = false;
        const auto unmountSibCover = nt::makeScopeGuard([&] {
            if (sibCoverMounted) umount2((sibAlbum).c_str(), 0);
        });
        require(mount((sibCoverDir).c_str(), (sibAlbum).c_str(),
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
                && !restored->scanRootReachable(library, "", "", confirmed)
                && !restored->scanRootReachable(library, "", "", confirmed, zeroProbe),
                "Sibling confirmation accepted covering album bind mount when statx mount IDs were cleared");
        }

        // Run full end-to-end Core + worker recovery with statx mount-ID bits cleared.
        {
            g_stripStatxMountIds.store(true, std::memory_order_relaxed);
            const auto restoreStatx = nt::makeScopeGuard([] {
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

        require(umount2((sibAlbum).c_str(), 0) == 0,
            "Could not unmount sibling-fallback covering bind mount");
        sibCoverMounted = false;
        {
            ScanRuntime runtime(profile, generation);
            runtime.caller.post([](AppCore &app) { app.ratingSyncService()->startCoreRatingWorker(); });
            runtime.scan(library);
            require(nt::waitFor([&] {
                const auto row = queryIntent(sibIntent);
                return row.size() == 1 && row[0][0] == std::string("11") && row[0][1] == std::string("1");
            }, 10000), "Unmounting sibling-fallback cover did not settle Matching (11, 1)");
            waitRatingIdle(runtime);
            require(digest(sibTrack) == sibTrackDigest,
                "Recovered sibling-fallback track altered digest");
            TagLib::FileRef ref((sibTrack).c_str(), false);
            require(!ref.isNull() && ref.file()->properties().value("RATING") == TagLib::StringList("85"),
                "Recovered sibling-fallback track did not preserve RATING 85");
            runtime.stop();
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    muzaiten::native::EventLoop loop;
    muzaiten::native::EventLoopScope loopScope(&loop);
    sqlite3_auto_extension(reinterpret_cast<void (*)()>(instrument));
    try {
        if (argc == 4 && std::string_view(argv[1]) == "--drop-capture-ack") return dropAck(argv[2], argv[3]);
        if (argc == 4 && std::string_view(argv[1]) == "--drop-binding-ack") return dropBinding(argv[2], argv[3]);
        if (argc == 3 && std::string_view(argv[1]) == "--nested-mount-regression") return nestedMountRegression(argv[2]);
        if (argc == 2 && std::string_view(argv[1]) == "--core-scan") return qualifyScan();
        if (argc == 2 && std::string_view(argv[1]) == "--large-file-moves") return qualifyLargeFileMoves();
        if (argc == 2 && std::string_view(argv[1]) == "--binding-backlog") return qualifyBindingBacklog();
        if (argc == 2 && std::string_view(argv[1]) == "--binding-root-coverage") return qualifyBindingRootCoverage();
        if (argc == 2 && std::string_view(argv[1]) == "--restored-library") return qualifyRestoredLibrary();
        if (argc == 5 && std::string_view(argv[1]) == "--binding-migration-read") return readBindingMigration(argv);
        if (argc == 3 && std::string_view(argv[1]) == "--file-rating-scan") return scanFileRatings(std::string(argv[2]));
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
        if (argc == 3 && std::string_view(argv[1]) == "--seed-historical-file") return seedHistoricalFile(std::string(argv[2]));
        if (argc == 3 && std::string_view(argv[1]) == "--read-retained-analysis") return retainedAnalysis(std::string(argv[2]));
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
