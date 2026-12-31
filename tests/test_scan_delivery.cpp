#include <algorithm>
#include <any>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <ranges>
#include <semaphore>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#define private public
#include "runtime/ScanService.h"
#include "native/EventLoop.h"
#include "scanner/ScanPipeline.h"
#include "app/AppCore.h"
#undef private

#include "NativeFingerprintCursorFixture.h"
#include "NativeRuntimeFixture.h"
#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsStore.h"
#include "native/SqliteDb.h"
#include "native/Utf8.h"
#include "player/PlayerCore.h"
#include "scanner/ScanDelivery.h"

namespace {

void appendLe16(std::vector<std::uint8_t> &b, std::uint16_t v)
{
    b.push_back(static_cast<std::uint8_t>(v & 0xffu));
    b.push_back(static_cast<std::uint8_t>((v >> 8) & 0xffu));
}

void appendLe32(std::vector<std::uint8_t> &b, std::uint32_t v)
{
    b.push_back(static_cast<std::uint8_t>(v & 0xffu));
    b.push_back(static_cast<std::uint8_t>((v >> 8) & 0xffu));
    b.push_back(static_cast<std::uint8_t>((v >> 16) & 0xffu));
    b.push_back(static_cast<std::uint8_t>((v >> 24) & 0xffu));
}

void appendBytes(std::vector<std::uint8_t> &b, std::string_view s)
{
    for (char c : s) b.push_back(static_cast<std::uint8_t>(c));
}

struct FileStatInfo {
    bool exists = false;
    std::int64_t mtimeSecs = 1;
    std::int64_t size = 0;
    mode_t mode = 0;
};

FileStatInfo statPath(const std::filesystem::path &path)
{
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) {
        return {};
    }
    return {true, static_cast<std::int64_t>(st.st_mtime), static_cast<std::int64_t>(st.st_size), st.st_mode & 07777};
}

bool setMtimeSecs(const std::filesystem::path &path, std::int64_t mtimeSecs)
{
    struct timespec ts[2] = {
        {0, UTIME_OMIT},
        {static_cast<time_t>(mtimeSecs), 0},
    };
    return ::utimensat(AT_FDCWD, path.c_str(), ts, 0) == 0;
}

std::vector<std::string> listRegularFiles(const std::filesystem::path &dir)
{
    std::vector<std::string> names;
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
        if (entry.is_regular_file(ec)) {
            names.push_back(entry.path().filename().string());
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}

std::string joinLines(const std::vector<std::string> &lines)
{
    std::string out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) out.push_back('\n');
        out += lines[i];
    }
    return out;
}

std::string sanitizeIdent(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (unsigned char c : text) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('_');
        }
    }
    return out;
}

class RecordingScanStore final : public ScanStore {
public:
    std::vector<ScanRoot> enabledRoots() const override
    {
        ++rootReads;
        return roots;
    }

    std::vector<std::string> pendingPaths(const std::string &directory, int limit,
        const std::vector<std::string> &, const std::vector<std::string> &) const override
    {
        pendingReads.emplace_back(directory, limit);
        std::vector<std::string> paths;
        const std::filesystem::path dirPath(directory);
        for (auto it = rows.cbegin(); it != rows.cend() && static_cast<int>(paths.size()) < limit; ++it) {
            if (!it->second.metadataScanned && !it->second.missing
                && (directory.empty() || std::filesystem::path(it->first).parent_path() == dirPath)) {
                paths.push_back(it->first);
            }
        }
        return paths;
    }

    int pendingCount() const override
    {
        ++countReads;
        return static_cast<int>(std::count_if(rows.cbegin(), rows.cend(), [](const auto &entry) {
            return !entry.second.metadataScanned && !entry.second.missing;
        }));
    }

    std::expected<std::unordered_map<std::string, TrackFingerprint>, std::string> fingerprints(const std::string &root) const override
    {
        ++fingerprintReads;
        if (refuseRead) return std::unexpected(std::string("selected reader refused"));
        std::unordered_map<std::string, TrackFingerprint> result;
        const std::string prefix = root + '/';
        for (auto it = rows.cbegin(); it != rows.cend(); ++it) {
            if (muzaiten::native::startsWith(it->first, prefix)) result.emplace(it->first, it->second);
        }
        return result;
    }

    void beginSession() override { events.emplace_back("begin"); }
    void endSession() override { events.emplace_back("end"); }
    void shutdown() override { stoppedState = true; stopped(); }
    bool isStopped() const override { return stoppedState; }

    void submitPlaceholders(const Run &run, std::vector<Track> tracks, std::shared_ptr<ScanDelivery> delivery) override
    {
        receive(delivery, [this, run, tracks = std::move(tracks)] {
            events.emplace_back("placeholders");
            submittedRuns.push_back(run);
            for (const auto &track : tracks) rows[track.path] = {track.fileMtime, track.fileSize, false};
            placeholdersCommitted(run.id, tracks.size());
        });
    }

    void submitTracks(const Run &run, std::vector<Track> tracks, std::shared_ptr<ScanDelivery> delivery) override
    {
        receive(delivery, [this, run, tracks = std::move(tracks)] {
            events.emplace_back("tags");
            submittedRuns.push_back(run);
            for (const auto &track : tracks) {
                rows[track.path] = {track.fileMtime, track.fileSize, true};
                if (!track.fullMetadataBlob.empty()) ++archivedTags;
            }
            tracksCommitted(run.id, tracks);
        });
    }

    void submitMissing(const Run &run, std::vector<std::string> paths, std::shared_ptr<ScanDelivery> delivery) override
    {
        receive(delivery, [this, run, paths = std::move(paths)] {
            events.emplace_back("missing");
            submittedRuns.push_back(run);
            for (const auto &path : paths) rows[path].missing = true;
            missingCommitted(paths);
        });
    }

    void submitPresent(const Run &run, std::vector<std::string> paths, std::shared_ptr<ScanDelivery> delivery) override
    {
        receive(delivery, [this, run, paths = std::move(paths)] {
            events.emplace_back("present");
            submittedRuns.push_back(run);
            presenceSizes.push_back(paths.size());
            for (const auto &path : paths) rows[path].missing = false;
            presentCommitted(paths);
        });
    }

    void stampRoot(const Run &run, std::string error, ScanRootAvailability) override
    {
        events.emplace_back("stamp");
        stamp = std::move(error);
        submittedRuns.push_back(run);
    }

    void whenCommitted(std::function<void()> done) override
    {
        muzaiten::native::postGuarded(*m_loop, aliveToken(), std::move(done));
    }

    std::vector<ScanRoot> roots;
    std::unordered_map<std::string, TrackFingerprint> rows;
    std::vector<std::string> events;
    std::string stamp;
    std::vector<Run> submittedRuns;
    std::vector<std::size_t> presenceSizes;
    mutable std::vector<std::pair<std::string, int>> pendingReads;
    mutable int rootReads = 0;
    mutable int countReads = 0;
    mutable std::atomic_int fingerprintReads = 0;
    int archivedTags = 0;
    int peakOutstanding = 0;
    bool refuseRead = false;

private:
    void receive(std::shared_ptr<ScanDelivery> delivery, std::function<void()> commit)
    {
        muzaiten::native::postGuarded(*m_loop, aliveToken(), [this, delivery = std::move(delivery), commit = std::move(commit)] {
            const auto state = delivery->state();
            peakOutstanding = std::max(peakOutstanding, state.emitted - state.released);
            if (!state.closed) commit();
            delivery->release();
        });
    }

    muzaiten::native::EventLoop *m_loop = &muzaiten::native::EventLoop::requireCurrent();
    bool stoppedState = false;
};

} // namespace

// Queued frontend scan commands reach a real runtime service and ingestion
// worker. Inline permits owning-thread setup of their isolated fixture stores.
class ScanDeliveryTest final {
public:
    NT_SUITE(ScanDeliveryTest)
        NT_CASE(tagBatchFailureStopsScanOnce)
        NT_CASE(fillFailureStopsFillOnce)
        NT_CASE(fingerprintsAreReadOffTheWindowConnection)
        NT_CASE(cancelDuringFingerprintReadStartsNothing)
        NT_CASE(scanWritesNeverRunOnTheWindowConnection)
        NT_CASE(scanKeepsTheRuntimeSelection)
        NT_CASE(windowWriteDuringScanIsKeptAndScanCompletes)
        NT_CASE(cancelMarksNothingMissing)
        NT_CASE(viewsReceiveCommittedRows)
        NT_CASE(returnRestoresOnlyScanMarkedOccurrences)
        NT_CASE(scanAndFillUseTheSelectedStore)
        NT_DATA_CASE(nestedRootsShareOneScanRegardlessOfOrder)
        NT_CASE(availabilityAndStampRefusalsAreReported)
        NT_CASE(repairsPlaylistAvailabilityAfterRefusal)
    NT_END_SUITE()

    void init()
    {
        m_state = std::make_unique<nt::TempDir>("scan-delivery-");
        NT_VERIFY(m_state->isValid());
        m_envGuards.clear();
        const auto root = m_state->filePath("state");
        m_envGuards.emplace_back("MUZAITEN_STATE_ROOT", root.string());
        for (const std::string_view kind : {"DATA", "STATE", "CACHE", "CONFIG"}) {
            m_envGuards.emplace_back(
                "MUZAITEN_" + std::string(kind) + "_DIR",
                (root / muzaiten::native::toLowerAscii(kind)).string());
        }
        m_envGuards.emplace_back("MUZAITEN_EXTENSIONS_PATH", "");
        m_envGuards.emplace_back("MUZAITEN_DEMO_SILENT_AUDIO", "1");
        m_outcomes.clear();
        m_notices.clear();
        m_runtime = std::make_unique<nt::RuntimeFixture>([] { return new nt::InertPlayback; });
        NT_VERIFY2(m_runtime->start(), m_runtime->startupError());
        m_core = &m_runtime->core();
        m_service = m_core->scanService();
    }

    void cleanup()
    {
        m_finishedConn.disconnect();
        m_noticeConn.disconnect();
        m_runtime.reset();
        m_core = nullptr;
        m_service = nullptr;
        m_state.reset();
        m_envGuards.clear();
    }

    // A scan accepted by this runtime writes through its worker into the library
    // selected at startup, even if a fresh resolver would now select a sibling.
    void scanKeepsTheRuntimeSelection()
    {
        const auto sibling = m_state->filePath("sibling/data");
        NT_VERIFY(m_state->mkpath("sibling/data"));
        const auto siblingFile = sibling / "library.sqlite";
        {
            Database sentinel("scan-generation-sentinel");
            NT_VERIFY2(sentinel.open(siblingFile.string()), sentinel.lastError());
        }
        const auto before = nt::readFileBytes(siblingFile);
        NT_VERIFY(before.has_value());
        const auto entries = listRegularFiles(sibling);

        nt::ScopedEnv dataOverride("MUZAITEN_DATA_DIR", sibling.string());

        const auto music = m_state->filePath("Music");
        const auto paths = writeAlbum(music, 1);
        NT_COMPARE(paths.size(), std::size_t{1});
        nt::SignalSpy finished(m_service->finished);
        m_runtime->client().post([musicStr = music.string()](AppCore &core) { core.scanService()->startScan(musicStr); });
        NT_TRY_VERIFY_WITH_TIMEOUT(!finished.empty() && !m_service->running(), 10000);
        const auto &outcome = finished.arg<0>(0);
        NT_VERIFY2(outcome.error.empty(), outcome.error);
        NT_VERIFY(!outcome.canceled);
        NT_COMPARE(m_core->database()->trackForPath(paths.front()).path, paths.front());
        NT_COMPARE(listRegularFiles(sibling), entries);
        const auto after = nt::readFileBytes(siblingFile);
        NT_VERIFY(after.has_value());
        NT_COMPARE(*after, *before);
    }

    // Claim: a tag batch that cannot be committed stops the scan and reports one
    // error; nothing after it is committed or marked missing, the scan is not
    // reported complete, and the connection stays usable. Rejects one modal
    // warning per batch followed by "Scan complete".
    void tagBatchFailureStopsScanOnce()
    {
        const auto root = m_state->filePath("Music");
        const auto paths = writeAlbum(root, 600);
        NT_COMPARE(paths.size(), std::size_t{600});
        Database *database = m_core->database();
        NT_VERIFY(database->beginTransaction());
        for (const std::string &path : paths) {
            // Known and scanned with a stale size, so the scan re-reads every file.
            NT_VERIFY2(database->upsertTrack(knownTrack(path, -1)), database->lastError());
        }
        const std::string absent = (root / "Artist/Album/absent.wav").string();
        NT_VERIFY(database->upsertTrack(knownTrack(absent, 1)));
        NT_VERIFY(database->commitTransaction());
        ScanRoot scanRoot;
        scanRoot.name = "Music";
        scanRoot.path = root.string();
        NT_VERIFY(database->saveScanRoot(scanRoot));
        startObserver(true);

        // In the file, so the ingestion service's connection meets it too.
        NT_VERIFY(libraryConnection().exec(
            "CREATE TRIGGER fail_tag_batches BEFORE UPDATE ON tracks "
            "BEGIN SELECT RAISE(ABORT, 'injected tag batch failure'); END").has_value());

        const auto enabled = database->enabledScanRoots();
        submitRoots(enabled);
        NT_VERIFY(m_service->m_scanRun > 0);
        NT_TRY_VERIFY_WITH_TIMEOUT(!m_service->m_scanActive, 20000);
        NT_VERIFY(m_runtime->drain());

        NT_COMPARE(m_outcomes.size(), std::size_t{1});
        NT_VERIFY(m_outcomes.front().error.find("injected tag batch failure") != std::string::npos);
        NT_VERIFY(database->scanRoots().at(0).lastError.find("injected tag batch failure") != std::string::npos);
        NT_VERIFY(!database->trackForPath(absent).missing);
        {
            auto count = libraryConnection().prepare("SELECT COUNT(*) FROM tracks WHERE file_size = -1");
            NT_VERIFY(count.has_value());
            auto row = count->step();
            NT_VERIFY(row.has_value() && *row);
            NT_COMPARE(count->columnInt(0), 600);
        }

        NT_VERIFY(libraryConnection().exec("DROP TRIGGER fail_tag_batches").has_value());
        NT_VERIFY2(database->beginTransaction(), database->lastError());
        NT_VERIFY(database->upsertTrack(knownTrack(paths.front(), 2)));
        NT_VERIFY2(database->commitTransaction(), database->lastError());
    }

    // Claim: a background fill whose batch cannot be committed stops after one
    // reported error and is not restarted against the same paths, while scan roots
    // the user queued stay queued. Rejects a modal warning per batch, a fill that
    // re-pumps the failing chunk forever, and a fill failure that drops the queue.
    void fillFailureStopsFillOnce()
    {
        const auto root = m_state->filePath("Music");
        const auto paths = writeAlbum(root, 300);
        NT_COMPARE(paths.size(), std::size_t{300});
        std::vector<Track> placeholders;
        for (const std::string &path : paths) placeholders.push_back(knownTrack(path, statPath(path).size));
        Database *database = m_core->database();
        NT_VERIFY2(database->insertEnumeratedPlaceholders(placeholders), database->lastError());
        NT_COMPARE(database->enumeratedOnlyCount(), 300);
        NT_VERIFY(libraryConnection().exec(
            "CREATE TRIGGER fail_fill BEFORE UPDATE ON tracks "
            "BEGIN SELECT RAISE(ABORT, 'injected fill failure'); END").has_value());
        int fills = 0;
        auto fillConn = m_service->finished.connectScoped([&](const ScanOutcome &outcome) {
            if (outcome.background) ++fills;
        });
        ScanRoot queued;
        queued.id = 7;
        queued.path = root.string();
        m_service->m_pendingRoots = {queued};
        startObserver(false);
        NT_TRY_VERIFY_WITH_TIMEOUT(fills == 1 && !m_service->m_fillActive, 20000);
        NT_VERIFY(m_runtime->drain());
        m_runtime->client().post([](AppCore &core) { core.scanService()->pumpMetadataFill(); });
        NT_VERIFY(m_runtime->drain());
        NT_COMPARE(fills, 1);
        NT_VERIFY(!m_service->m_fillActive);
        NT_COMPARE(m_outcomes.size(), std::size_t{1});
        NT_VERIFY(m_outcomes.front().background);
        NT_VERIFY(m_outcomes.front().error.find("injected fill failure") != std::string::npos);
        NT_COMPARE(database->enumeratedOnlyCount(), 300);
        NT_VERIFY(!m_service->m_session);
        NT_COMPARE(m_service->m_pendingRoots.size(), std::size_t{1});
        NT_COMPARE(m_service->m_pendingRoots.front().id, 7);
        NT_VERIFY(libraryConnection().exec("DROP TRIGGER fail_fill").has_value());
        NT_VERIFY2(database->beginTransaction(), database->lastError());
        NT_VERIFY2(database->commitTransaction(), database->lastError());
    }

    // Claim: fingerprints are read over the scan worker's own connection. Rejects
    // reading them over the owning runtime's connection, where the local view
    // injects an error without affecting the worker's connection.
    void fingerprintsAreReadOffTheWindowConnection()
    {
        const auto root = m_state->filePath("Music");
        const auto paths = writeAlbum(root, 50);
        NT_COMPARE(paths.size(), std::size_t{50});
        Database *database = m_core->database();
        NT_VERIFY(database->beginTransaction());
        for (const std::string &path : paths) {
            NT_VERIFY2(database->upsertTrack(knownTrack(path, statPath(path).size)), database->lastError());
        }
        NT_VERIFY(database->commitTransaction());
        startObserver(true);
        const std::string fixtureError = nt::FingerprintCursorFixture::install(libraryConnection());
        NT_VERIFY2(fixtureError.empty(), fixtureError);

        submitScan(root);
        NT_TRY_VERIFY_WITH_TIMEOUT(!m_service->m_scanActive, 20000);
        NT_VERIFY(m_runtime->drain());
        NT_COMPARE(m_outcomes.size(), std::size_t{1});
        NT_VERIFY2(m_outcomes.front().error.empty(), m_outcomes.front().error);
        NT_COMPARE(m_outcomes.front().indexed, 0);
        NT_COMPARE(m_outcomes.front().skipped, 50);
    }

    // Regression guard: a scan canceled while its fingerprints load enumerates and
    // writes nothing, and no second scan starts until the first has ended.
    void cancelDuringFingerprintReadStartsNothing()
    {
        const auto root = m_state->filePath("Music");
        NT_COMPARE(writeAlbum(root, 50).size(), std::size_t{50});
        startObserver(true);
        auto gate = std::make_shared<std::counting_semaphore<>>(0);
        auto entered = std::make_shared<std::atomic_bool>(false);
        const auto release = nt::makeScopeGuard([gate] { gate->release(); });
        auto admission = m_service->busyChanged.connectScoped([&](bool active) {
            if (!active || !m_service->m_scan) return;
            auto load = m_service->m_scan->m_options.loadFingerprints;
            m_service->m_scan->m_options.loadFingerprints = [load = std::move(load), gate, entered]() {
                entered->store(true);
                if (!gate->try_acquire_for(std::chrono::seconds(10)))
                    return std::expected<std::unordered_map<std::string, TrackFingerprint>, std::string>(
                        std::unexpected(std::string("Fingerprint fixture gate timed out")));
                return load();
            };
        });
        m_runtime->client().post([rootStr = root.string()](AppCore &core) {
            core.scanService()->startScan(rootStr);
            core.scanService()->cancel();
            core.scanService()->startScan(rootStr);
        });
        NT_VERIFY(m_runtime->drain());
        NT_TRY_VERIFY(entered->load());
        admission.disconnect();
        NT_TRY_VERIFY(std::ranges::contains(m_notices, std::string("A scan is already running")));
        gate->release();
        NT_TRY_VERIFY_WITH_TIMEOUT(!m_service->m_scanActive, 20000);
        NT_VERIFY(m_runtime->drain());
        NT_COMPARE(m_core->database()->enumeratedOnlyCount(), 0);
        NT_COMPARE(m_outcomes.size(), std::size_t{1});
        NT_VERIFY(m_outcomes.front().canceled);

        submitScan(root);
        NT_TRY_VERIFY_WITH_TIMEOUT(!m_service->m_scanActive, 20000);
        NT_VERIFY(m_runtime->drain());
        NT_COMPARE(m_core->database()->enumeratedOnlyCount(), 50);
    }

    // Claim: scan and fill writes use the ingestion connection: placeholders,
    // re-read tags, missing marks, root stamps and filled tags all commit there.
    // Rejects writes through the owning runtime's connection, where local triggers
    // abort every write to tracks or scan_roots.
    void scanWritesNeverRunOnTheWindowConnection()
    {
        const auto root = m_state->filePath("Music");
        const auto fresh = writeAlbum(root, 600);
        NT_COMPARE(fresh.size(), std::size_t{600});
        const auto changed = writeFiles(root / "Artist/Known", 3);
        NT_COMPARE(changed.size(), std::size_t{3});
        Database *database = m_core->database();
        NT_VERIFY(database->beginTransaction());
        for (const std::string &path : changed) NT_VERIFY(database->upsertTrack(knownTrack(path, -1)));
        const std::string gone = (root / "Artist/Known/gone.wav").string();
        NT_VERIFY(database->upsertTrack(knownTrack(gone, 1)));
        NT_VERIFY(database->commitTransaction());
        ScanRoot scanRoot;
        scanRoot.name = "Music";
        scanRoot.path = root.string();
        NT_VERIFY(database->saveScanRoot(scanRoot));
        startObserver(false);

        for (const std::string_view statement : {"INSERT ON main.tracks", "UPDATE ON main.tracks",
                                                 "UPDATE ON main.scan_roots"}) {
            const std::string name = "window_write_" + sanitizeIdent(statement);
            auto res = libraryConnection().exec(
                "CREATE TEMP TRIGGER " + name + " BEFORE " + std::string(statement)
                + " BEGIN SELECT RAISE(ABORT, 'scan write on the window connection'); END");
            NT_VERIFY2(res.has_value(), res ? "" : res.error());
        }

        const auto enabled = database->enabledScanRoots();
        submitRoots(enabled);
        NT_VERIFY(m_service->m_scanRun > 0);
        NT_TRY_VERIFY_WITH_TIMEOUT(std::ranges::any_of(m_outcomes, [](const ScanOutcome &o) {
            return o.drained || !o.error.empty();
        }), 60000);
        NT_TRY_VERIFY_WITH_TIMEOUT(!m_service->m_scanActive && !m_service->m_fillActive, 20000);
        NT_VERIFY(m_runtime->drain());

        for (const auto &outcome : m_outcomes) {
            NT_VERIFY2(outcome.error.empty(), outcome.error);
        }
        NT_VERIFY(std::ranges::any_of(m_outcomes, [](const ScanOutcome &o) { return !o.background && o.error.empty(); }));
        NT_VERIFY(std::ranges::any_of(m_outcomes, [](const ScanOutcome &o) { return o.background && o.drained; }));
        NT_COMPARE(database->enumeratedOnlyCount(), 0);
        NT_COMPARE(countTracks("metadata_scanned = 1 AND missing = 0"), 603);
        NT_COMPARE(countTracks("file_size = -1"), 0);
        NT_COMPARE(database->missingTrackPaths(), (std::vector<std::string>{gone}));
        const ScanRoot stamped = database->scanRoots().at(0);
        NT_VERIFY(stamped.lastError.empty());
        NT_VERIFY(!stamped.lastScannedAt.empty());
    }

    // Claim: an independent caller's rating edit while a scan commits, whose
    // transaction holds the library's write lock across event-loop turns
    // and then ratings written between scan commits, is kept, and the scan waits
    // for it and completes. Rejects scan writes that share the caller's
    // connection or fail with "database is locked" instead of waiting.
    void windowWriteDuringScanIsKeptAndScanCompletes()
    {
        const auto root = m_state->filePath("Music");
        const auto known = writeAlbum(root, 600);
        NT_COMPARE(known.size(), std::size_t{600});
        NT_COMPARE(writeFiles(root / "Artist/New", 600).size(), std::size_t{600});
        Database *database = m_core->database();
        NT_VERIFY(database->beginTransaction());
        for (const std::string &path : known) NT_VERIFY(database->upsertTrack(knownTrack(path, -1)));
        NT_VERIFY(database->commitTransaction());
        startObserver(true);

        auto &loop = muzaiten::native::EventLoop::requireCurrent();
        muzaiten::native::AliveGuard observations;
        auto placeholdersSubmitted = std::make_shared<std::atomic_bool>(false);
        auto reading = std::make_shared<std::atomic_bool>(false);
        auto tagGate = std::make_shared<std::counting_semaphore<>>(0);
        bool transactionOpen = false;
        const auto release = nt::makeScopeGuard([&] {
            tagGate->release();
            if (transactionOpen) database->rollbackTransaction();
        });
        auto busyConn = m_service->busyChanged.connectScoped([&](bool active) {
            if (!active || !m_service->m_scan) return;
            m_service->m_scan->enumeratedReady.connect(
                [placeholdersSubmitted](const std::vector<Track> &) { placeholdersSubmitted->store(true); });
            m_service->m_scan->progress.connect(
                [tagGate, reading](std::int64_t, std::int64_t, std::int64_t, const std::string &phase) {
                    if (phase == "reading" && !reading->exchange(true)) {
                        (void)tagGate->try_acquire_for(std::chrono::seconds(10));
                    }
                });
        });
        bool heldForTags = false;
        bool committedForTags = false;
        std::vector<std::string> lockErrors;
        auto progressConn = m_runtime->client().scanProgress.connectScoped([&, tok = observations.token()](const ScanProgress &progress) {
            if (heldForTags || progress.phase != "reading") return;
            heldForTags = true;
            transactionOpen = database->beginTransaction();
            if (!transactionOpen || !database->setUserTrackRating(known.back(), 70)) lockErrors.push_back(database->lastError());
            tagGate->release();
            loop.scheduleAfter(std::chrono::milliseconds(300), [&, tok] {
                if (!tok.alive()) return;
                if (!database->commitTransaction()) lockErrors.push_back(database->lastError());
                else transactionOpen = false;
                committedForTags = true;
            });
        });
        // Hold the independent caller connection before admitting the scan. The
        // first placeholder submission proves its ingestion write is queued.
        NT_VERIFY(database->beginTransaction());
        transactionOpen = true;
        NT_VERIFY2(database->setUserTrackRating(known.front(), 60), database->lastError());
        submitScan(root);
        NT_VERIFY(m_service->m_scanRun > 0);
        NT_TRY_VERIFY(placeholdersSubmitted->load());
        for (const std::string &path : known) NT_VERIFY2(database->setUserTrackRating(path, 60), database->lastError());
        NT_VERIFY2(database->commitTransaction(), database->lastError());
        transactionOpen = false;

        std::size_t next = 0;
        std::vector<std::string> rejected;
        muzaiten::native::NativeTimer edits(loop);
        edits.setSingleShot(false);
        edits.onTimeout([&] {
            if (next < known.size() && !database->setUserTrackRating(known.at(next++), 80)) rejected.push_back(database->lastError());
        });
        edits.start(2);
        NT_TRY_VERIFY_WITH_TIMEOUT(!m_service->m_scanActive, 30000);
        edits.stop();
        NT_VERIFY(m_runtime->drain());
        NT_TRY_VERIFY(committedForTags);

        NT_TRY_VERIFY(heldForTags);
        NT_VERIFY2(lockErrors.empty(), joinLines(lockErrors));
        NT_VERIFY2(rejected.empty(), joinLines(rejected));
        NT_COMPARE(m_outcomes.size(), std::size_t{1});
        NT_VERIFY2(m_outcomes.front().error.empty(), m_outcomes.front().error);
        NT_COMPARE(m_outcomes.front().enumerated, 1200);
        NT_COMPARE(m_outcomes.front().indexed, 600);
        NT_COMPARE(m_outcomes.front().skipped, 0);
        NT_COMPARE(countTracks("file_size = -1"), 0);
        NT_COMPARE(database->enumeratedOnlyCount(), 600);
        {
            auto ratings = libraryConnection().prepare("SELECT COUNT(*), MIN(rating_0_100) FROM user_track_ratings");
            NT_VERIFY(ratings.has_value());
            auto row = ratings->step();
            NT_VERIFY(row.has_value() && *row);
            NT_COMPARE(ratings->columnInt(0), 600);
            NT_VERIFY(ratings->columnInt(1) >= 60);
        }
        NT_VERIFY(database->trackRatingSnapshot(known.front()).hasUserRating);
    }

    // Regression guard: a scan canceled after its first committed placeholder
    // chunk keeps what was committed, writes no later chunk, marks nothing
    // missing and reports the cancel once. Rejects a missing-file pass that runs
    // for a canceled scan.
    void cancelMarksNothingMissing()
    {
        const auto root = m_state->filePath("Music");
        NT_COMPARE(writeAlbum(root, 2048).size(), std::size_t{2048});
        Database *database = m_core->database();
        const std::string gone = (root / "Artist/Album/gone.wav").string();
        NT_VERIFY(database->upsertTrack(knownTrack(gone, 1)));
        ScanRoot scanRoot;
        scanRoot.name = "Music";
        scanRoot.path = root.string();
        NT_VERIFY(database->saveScanRoot(scanRoot));
        startObserver(true);
        auto gate = std::make_shared<std::counting_semaphore<>>(0);
        auto first = std::make_shared<std::atomic_bool>(true);
        const auto release = nt::makeScopeGuard([gate] { gate->release(); });
        muzaiten::native::AliveGuard observations;
        auto busyConn = m_service->busyChanged.connectScoped([&](bool active) {
            if (!active || !m_service->m_scan) return;
            m_service->m_scan->enumeratedReady.connect(
                [gate, first](const std::vector<Track> &) {
                    if (first->exchange(false)) (void)gate->try_acquire_for(std::chrono::seconds(10));
                });
        });
        auto placeConn = m_service->m_store->placeholdersCommitted.connectScoped([this, gate, tok = observations.token()](std::uint64_t, std::size_t) {
            m_runtime->client().post([](AppCore &core) { core.scanService()->cancel(); });
            m_runtime->client().barrier(tok, [gate] { gate->release(); });
        });
        const auto enabled = database->enabledScanRoots();
        submitRoots(enabled);
        NT_TRY_VERIFY_WITH_TIMEOUT(!m_service->m_scanActive, 20000);
        NT_VERIFY(m_runtime->drain());
        NT_COMPARE(m_outcomes.size(), std::size_t{1});
        NT_VERIFY2(m_outcomes.front().error.empty(), m_outcomes.front().error);
        NT_VERIFY(m_outcomes.front().canceled);
        NT_VERIFY(!database->trackForPath(gone).missing);
        NT_COMPARE(countTracks("missing <> 0"), 0);
        const int committed = database->enumeratedOnlyCount();
        NT_VERIFY2(committed >= 512 && committed < 2048, std::to_string(committed));
        NT_COMPARE(committed % 512, 0);
        NT_COMPARE(database->scanRoots().at(0).lastError, std::string("Canceled"));
    }

    // Claim: when the frontend hears of a commit, an independent connection sees
    // the committed rows and an incremental refresh is scheduled; committed tag
    // results also update the play queue. Rejects a notification that runs ahead
    // of its commit or reaches no view.
    void viewsReceiveCommittedRows()
    {
        const auto root = m_state->filePath("Music");
        NT_COMPARE(writeAlbum(root, 1100).size(), std::size_t{1100});
        const auto changed = writeFiles(root / "Artist/Known", 3);
        NT_COMPARE(changed.size(), std::size_t{3});
        Database *database = m_core->database();
        NT_VERIFY(database->beginTransaction());
        for (const std::string &path : changed) NT_VERIFY(database->upsertTrack(knownTrack(path, -1)));
        NT_VERIFY(database->commitTransaction());
        startObserver(true);
        Track queued = database->trackForPath(changed.front());
        queued.title = "Stale queued title";
        auto *player = m_runtime->client().player();
        player->appendTracks({queued});

        NT_VERIFY(m_runtime->drain());
        NT_TRY_COMPARE(player->queue().size(), std::size_t{1});
        NT_COMPARE(player->queue().front().title, std::string("Stale queued title"));
        ScanStore *store = m_service->m_store.get();
        std::size_t committed = 0;
        std::vector<std::string> seen;
        int libraryNotifications = 0;
        auto libConn = m_runtime->client().libraryChanged.connectScoped([&] { ++libraryNotifications; });
        auto *obsLoop = &muzaiten::native::EventLoop::requireCurrent();
        muzaiten::native::AliveGuard obsAlive;
        auto pConn = store->placeholdersCommitted.connectScoped(obsAlive.token(), [&, obsLoop, tok = obsAlive.token()](std::uint64_t, std::size_t rows) {
            muzaiten::native::postGuarded(*obsLoop, tok, [&, rows]() {
                committed += rows;
                const bool visible = countTracks("metadata_scanned = 0") >= static_cast<int>(committed);
                seen.push_back("placeholders " + std::to_string(committed) + " visible " + (visible ? "1" : "0"));
            });
        });
        auto tConn = store->tracksCommitted.connectScoped(obsAlive.token(), [&, obsLoop, tok = obsAlive.token()](std::uint64_t, const std::vector<Track> &tracks) {
            muzaiten::native::postGuarded(*obsLoop, tok, [&, sz = tracks.size()]() {
                seen.push_back("tracks " + std::to_string(sz) + " visible "
                               + std::to_string(countTracks("file_size <> -1 AND metadata_scanned = 1")));
            });
        });
        submitScan(root);
        NT_TRY_VERIFY_WITH_TIMEOUT(!m_service->m_scanActive, 20000);
        NT_VERIFY(m_runtime->drain());

        NT_COMPARE(seen, (std::vector<std::string>{
            "placeholders 512 visible 1",
            "placeholders 1024 visible 1",
            "placeholders 1100 visible 1",
            "tracks 3 visible 3",
        }));
        NT_VERIFY(libraryNotifications >= 4);
        NT_TRY_VERIFY(player->queue().front().title != "Stale queued title");
        NT_COMPARE(player->queue().front().path, changed.front());
    }

    // The normal runtime retains file IDs, archived tags and separate playlist
    // and queue occurrences through an outage and same-signature reappearance.
    void returnRestoresOnlyScanMarkedOccurrences()
    {
        const auto root = m_state->filePath("Music%_");
        const auto topLevel = writeFiles(root, 1);
        const auto subdirectory = root / "subdirectory";
        const auto nested = writeFiles(subdirectory, 1);
        NT_COMPARE(topLevel.size(), std::size_t{1});
        NT_COMPARE(nested.size(), std::size_t{1});
        const std::string target = topLevel.front();
        const std::string other = nested.front();
        const std::string sibling = root.string() + "-sibling/no-audio.wav";
        const std::string differentCase = m_state->filePathString("music%_/different-case.wav");
        auto &db = *m_core->database();
        auto &playlists = *m_core->playlistDatabase();
        NT_VERIFY(db.upsertTrack(knownTrack(sibling, 1)));
        NT_VERIFY(db.upsertTrack(knownTrack(differentCase, 1)));
        NT_VERIFY(db.saveScanRoot(ScanRoot{.path = root.string()}));
        const int rootId = db.scanRoots().front().id;

        nt::SignalSpy finished(m_service->finished);
        const auto scan = [&] {
            const auto previous = finished.size();
            m_runtime->client().post([](AppCore &core) { core.scanService()->scanEnabledSourceDirectories(); });
            NT_TRY_VERIFY_WITH_TIMEOUT(finished.size() > previous && !m_service->running(), 10000);
            NT_VERIFY(m_runtime->drain());
        };
        std::fprintf(stderr, "presence stage initial\n");
        scan();
        NT_COMPARE(finished.size(), std::size_t{2});
        NT_COMPARE(db.enumeratedOnlyCount(), 0);
        NT_VERIFY(std::get<0>(finished.last()).drained);
        const Track stored = db.trackForPath(target);
        NT_VERIFY(!stored.path.empty());
        NT_COMPARE(stored.scanError, std::string());
        NT_VERIFY(db.setUserTrackRating(target, 90));
        const std::int64_t playlist = playlists.createPlaylist("Repeated tracks");
        const PlaylistItem repeat{.trackPath = target, .titleSnapshot = stored.title};
        const PlaylistItem unrelated{.trackPath = other};
        PlaylistItem intentionallyMissing = repeat;
        intentionallyMissing.status = PlaylistItemStatus::Missing;
        PlaylistItem unresolved = repeat;
        unresolved.status = PlaylistItemStatus::MultiMatch;
        const auto ids = playlists.appendItems(playlist, {repeat, unrelated, repeat, intentionallyMissing, unresolved});
        NT_COMPARE(ids.size(), std::size_t{5});
        Track queued = db.trackForPath(target);
        queued.title = "Retained queue title";
        m_core->player()->appendTracks({queued, db.trackForPath(other), queued});
        auto *player = m_runtime->client().player();
        NT_TRY_COMPARE(player->queue().size(), std::size_t{3});

        struct RawRow {
            std::int64_t id = 0;
            std::vector<std::uint8_t> data;
            std::string scannedAt;
            bool operator==(const RawRow &) const = default;
        };
        const auto raw = [&]() -> std::optional<RawRow> {
            auto query = libraryConnection().prepare(
                "SELECT t.id, m.data, t.scanned_at FROM tracks t "
                "JOIN track_metadata m ON m.track_id = t.id WHERE t.path = ?");
            if (!query) return std::nullopt;
            (void)query->bind(1, target);
            auto row = query->step();
            if (!row || !*row) return std::nullopt;
            const auto blob = query->columnBlobView(1);
            return RawRow{
                query->columnInt64(0),
                std::vector<std::uint8_t>(blob.begin(), blob.end()),
                query->columnText(2),
            };
        };
        const auto original = raw();
        NT_VERIFY(original.has_value());
        NT_VERIFY(!original->data.empty());
        NT_VERIFY(libraryConnection().exec("CREATE TABLE presence_changes (kind TEXT NOT NULL)").has_value());
        NT_VERIFY(libraryConnection().exec("CREATE TRIGGER measure_presence AFTER UPDATE ON tracks "
                                           "BEGIN INSERT INTO presence_changes VALUES('track'); END").has_value());
        NT_VERIFY(libraryConnection().exec("CREATE TRIGGER measure_archive AFTER UPDATE ON track_metadata "
                                           "BEGIN INSERT INTO presence_changes VALUES('archive'); END").has_value());
        const auto writes = [&] {
            auto query = libraryConnection().prepare("SELECT kind FROM presence_changes ORDER BY rowid");
            std::vector<std::string> rows;
            if (!query) return rows;
            while (true) {
                auto r = query->step();
                if (!r || !*r) break;
                rows.push_back(query->columnText(0));
            }
            return rows;
        };
        std::vector<std::string> receipts;
        nt::SignalSpy libraryChanges(m_service->libraryChanged);
        nt::SignalSpy playlistChanges(m_service->playlistsChanged);
        auto tagsConn = m_service->tracksCommitted.connectScoped([&](const std::vector<Track> &) { receipts.emplace_back("tags"); });
        auto missingConn = m_service->tracksMarkedMissing.connectScoped([&](const std::vector<std::string> &paths) {
            NT_COMPARE(paths, (std::vector<std::string>{target}));
            NT_VERIFY(db.trackForPath(target).missing);
            const auto plItems = playlists.items(playlist);
            NT_COMPARE(plItems.front().status, PlaylistItemStatus::Missing);
            receipts.emplace_back("missing");
        });
        auto presentConn = m_service->tracksMarkedPresent.connectScoped([&](const std::vector<std::string> &paths) {
            NT_COMPARE(paths, (std::vector<std::string>{target}));
            NT_VERIFY(!db.trackForPath(target).missing);
            const auto plItems = playlists.items(playlist);
            NT_COMPARE(plItems.front().status, PlaylistItemStatus::Matched);
            receipts.emplace_back("present");
        });
        auto finConn = m_service->finished.connectScoped([&](const ScanOutcome &outcome) {
            if (outcome.enumerationIncomplete) {
                NT_VERIFY(!db.scanRoots().front().lastError.empty());
            }
            receipts.emplace_back("finished");
        });

        const auto away = m_state->filePath("away.wav");
        std::error_code ec;
        std::fprintf(stderr, "presence stage nonempty missing\n");
        std::filesystem::rename(target, away, ec);
        NT_VERIFY(!ec);
        scan();
        NT_COMPARE(receipts, (std::vector<std::string>{"missing", "finished"}));
        NT_COMPARE(writes(), (std::vector<std::string>{"track"}));
        NT_COMPARE(db.missingTrackPaths(), (std::vector<std::string>{target}));
        NT_COMPARE(libraryChanges.size(), std::size_t{2});
        NT_COMPARE(playlistChanges.size(), std::size_t{1});
        NT_TRY_VERIFY(player->queue().at(0).missing && player->queue().at(2).missing);

        std::fprintf(stderr, "presence stage unchanged return\n");
        libraryChanges.clear();
        playlistChanges.clear();
        const auto fingerprint = statPath(away).mtimeSecs;
        std::filesystem::rename(away, target, ec);
        NT_VERIFY(!ec);
        NT_COMPARE(statPath(target).mtimeSecs, fingerprint);
        NT_COMPARE(statPath(target).size, stored.fileSize);
        NT_VERIFY(libraryConnection().exec("DELETE FROM presence_changes").has_value());
        receipts.clear();
        scan();
        NT_COMPARE(receipts, (std::vector<std::string>{"present", "finished"}));
        NT_COMPARE(writes(), (std::vector<std::string>{"track"}));
        NT_VERIFY(raw() == original);
        NT_COMPARE(libraryChanges.size(), std::size_t{2});
        NT_COMPARE(playlistChanges.size(), std::size_t{1});
        NT_COMPARE(db.trackForPath(target).effectiveRating0To100, 90);
        NT_COMPARE(db.tracksForDirectory(root.string()).size(), std::size_t{1});
        NT_COMPARE(db.tracksForDirectory(subdirectory.string()).size(), std::size_t{1});
        NT_TRY_VERIFY(!player->queue().at(0).missing && !player->queue().at(2).missing);
        NT_COMPARE(player->queue().at(0).title, queued.title);
        NT_COMPARE(player->queue().at(1).path, other);
        const auto rows = playlists.items(playlist);
        NT_COMPARE(rows.size(), ids.size());
        for (std::size_t index = 0; index < ids.size(); ++index) {
            NT_COMPARE(rows.at(index).id, ids.at(index));
            NT_COMPARE(rows.at(index).ordinal, static_cast<int>(index));
        }
        NT_COMPARE(rows.at(0).status, PlaylistItemStatus::Matched);
        NT_COMPARE(rows.at(2).status, PlaylistItemStatus::Matched);
        NT_COMPARE(rows.at(3).status, PlaylistItemStatus::Missing);
        NT_COMPARE(rows.at(4).status, PlaylistItemStatus::MultiMatch);

        std::fprintf(stderr, "presence stage no change\n");
        libraryChanges.clear();
        playlistChanges.clear();
        NT_VERIFY(libraryConnection().exec("DELETE FROM presence_changes").has_value());
        receipts.clear();
        scan();
        NT_COMPARE(receipts, (std::vector<std::string>{"finished"}));
        NT_VERIFY(writes().empty());
        NT_COMPARE(std::get<0>(finished.last()).skipped, 2);
        NT_COMPARE(libraryChanges.size(), std::size_t{1});
        NT_COMPARE(playlistChanges.size(), std::size_t{0});

        std::fprintf(stderr, "presence stage partial\n");
        const mode_t permissions = statPath(subdirectory).mode;
        NT_COMPARE(::chmod(subdirectory.c_str(), 0), 0);
        const auto restore = nt::makeScopeGuard([&] { (void)::chmod(subdirectory.c_str(), permissions); });
        receipts.clear();
        scan();
        NT_COMPARE(receipts, (std::vector<std::string>{"finished"}));
        NT_VERIFY(std::get<0>(finished.last()).enumerationIncomplete);
        NT_VERIFY(db.missingTrackPaths().empty());
        NT_VERIFY(writes().empty());
        NT_COMPARE(::chmod(subdirectory.c_str(), permissions), 0);

        std::fprintf(stderr, "presence stage empty\n");
        const auto unmounted = m_state->filePath("unmounted");
        std::filesystem::rename(root, unmounted, ec);
        NT_VERIFY(!ec);
        NT_VERIFY(std::filesystem::create_directories(root, ec) || std::filesystem::is_directory(root));
        receipts.clear();
        scan();
        NT_COMPARE(receipts, (std::vector<std::string>{"finished"}));
        NT_VERIFY(writes().empty());
        NT_VERIFY(std::get<0>(finished.last()).enumerationIncomplete);
        NT_VERIFY(db.scanRoots().front().lastError.find("no audio files") != std::string::npos);
        NT_VERIFY(db.missingTrackPaths().empty());
        {
            const auto plItems = playlists.items(playlist);
            NT_COMPARE(plItems.front().status, PlaylistItemStatus::Matched);
        }
        NT_VERIFY(!player->queue().front().missing);

        std::fprintf(stderr, "presence stage mount absent\n");
        NT_VERIFY(std::filesystem::remove(root, ec));
        scan();
        NT_VERIFY(std::get<0>(finished.last()).enumerationIncomplete);
        NT_VERIFY(db.scanRoots().front().lastError.find("unavailable") != std::string::npos);
        NT_VERIFY(writes().empty());
        NT_VERIFY(db.missingTrackPaths().empty());

        std::fprintf(stderr, "presence stage prepare changed file\n");
        std::filesystem::rename(unmounted, root, ec);
        NT_VERIFY(!ec);
        NT_VERIFY(setMtimeSecs(target, fingerprint + 8));
        receipts.clear();
        libraryChanges.clear();
        playlistChanges.clear();
        std::fprintf(stderr, "presence stage changed file\n");
        scan();
        NT_COMPARE(receipts, (std::vector<std::string>{"tags", "finished"}));
        const auto w = writes();
        NT_COMPARE(std::count(w.begin(), w.end(), std::string("track")), std::ptrdiff_t{1});
        NT_COMPARE(std::count(w.begin(), w.end(), std::string("archive")), std::ptrdiff_t{1});
        NT_COMPARE(libraryChanges.size(), std::size_t{2});
        NT_COMPARE(playlistChanges.size(), std::size_t{0});
        NT_COMPARE(std::get<0>(finished.last()).indexed, 1);
        const auto rootsAfter = db.scanRoots();
        NT_COMPARE(rootsAfter.front().id, rootId);
        NT_VERIFY(rootsAfter.front().lastError.empty());
        std::fprintf(stderr, "presence stage done\n");
    }

    void nestedRootsShareOneScanRegardlessOfOrder_data()
    {
        nt::addRow("nested first", std::vector<int>{1, 2, 0}, std::vector<int>{13, 11});
        nt::addRow("outer first", std::vector<int>{0, 1, 2}, std::vector<int>{11, 13});
        nt::addRow("nested alone", std::vector<int>{1}, std::vector<int>{12});
    }

    // One request scans the outermost selected roots. A nested root can still
    // be scanned explicitly, and a similarly named sibling is independent.
    void nestedRootsShareOneScanRegardlessOfOrder()
    {
        const auto &[selection, expected] = nt::fetch<std::vector<int>, std::vector<int>>();
        const auto outer = m_state->filePath("albums");
        const auto nested = outer / "edition";
        const auto sibling = m_state->filePath("albums-extra");
        NT_VERIFY(m_state->mkpath("albums/edition"));
        NT_VERIFY(m_state->mkpath("albums-extra"));
        const std::vector<ScanRoot> configured{{.id = 11, .path = outer.string()},
                                               {.id = 12, .path = nested.string()},
                                               {.id = 13, .path = sibling.string()}};
        auto selected = std::make_unique<RecordingScanStore>();
        auto &store = *selected;
        for (int index : selection)
            store.roots.push_back(configured[static_cast<std::size_t>(index)]);
        ScanService service(std::move(selected), *m_core->settings());
        nt::SignalSpy finished(service.finished);
        const auto stop = nt::makeScopeGuard([&] {
            service.shutdown();
            if (!nt::waitFor([&] { return service.idle(); }, 10000))
                NT_RECORD_FAILURE("Scan service did not stop");
        });
        service.scanEnabledSourceDirectories();
        NT_TRY_VERIFY_WITH_TIMEOUT(!finished.empty() && !service.running(), 10000);
        std::vector<int> stamped;
        for (const auto &run : store.submittedRuns)
            stamped.push_back(run.rootId);
        NT_COMPARE(stamped, expected);
    }

    // A selected store supplies all scan state and receives the real producer's
    // raw tag results, availability batches and completion. A legacy read or a
    // receipt ahead of the selected writer cannot satisfy these assertions.
    void scanAndFillUseTheSelectedStore()
    {
        auto selected = std::make_unique<RecordingScanStore>();
        auto &store = *selected;
        ScanService service(std::move(selected), *m_core->settings());
        const auto stop = nt::makeScopeGuard([&] {
            service.shutdown();
            if (!nt::waitFor([&] { return service.idle(); }, 10000)) {
                NT_RECORD_FAILURE("The selected scan service did not stop");
            }
        });
        auto finConn = service.finished.connectScoped([&](const ScanOutcome &) {
            store.events.emplace_back("finished");
        });
        nt::SignalSpy finished(service.finished);
        const auto scan = [&] {
            const auto previous = finished.size();
            service.scanEnabledSourceDirectories();
            NT_TRY_VERIFY_WITH_TIMEOUT(finished.size() > previous && !service.running(), 10000);
        };
        const auto root = m_state->filePath("routed");
        const auto stable = writeFiles(root, 1);
        NT_COMPARE(stable.size(), std::size_t{1});
        const auto priority = root / "return";
        const auto returning = writeFiles(priority, 260);
        NT_COMPARE(returning.size(), std::size_t{260});
        const auto empty = m_state->filePath("new-empty");
        NT_VERIFY(m_state->mkpath("new-empty"));
        store.roots = {ScanRoot{.id = 42, .path = empty.string()}};
        scan();
        NT_VERIFY(!std::get<0>(finished.last()).enumerationIncomplete);
        NT_COMPARE(store.events, (std::vector<std::string>{"begin", "stamp", "finished", "end"}));

        store.roots = {ScanRoot{.id = 43, .path = root.string()}};
        store.events.clear();
        service.scanEnabledSourceDirectories();
        service.ensureDirectoryScanned(priority.string());
        NT_TRY_VERIFY_WITH_TIMEOUT(!service.running(), 10000);
        NT_COMPARE(store.rows.size(), std::size_t{261});
        NT_COMPARE(store.archivedTags, 261);
        NT_VERIFY(store.events.size() > 3);
        NT_COMPARE(store.events.at(1), std::string("placeholders"));
        NT_COMPARE(store.events.at(2), std::string("stamp"));
        NT_COMPARE(store.events.at(3), std::string("finished"));
        NT_COMPARE(std::count(store.events.begin(), store.events.end(), std::string("tags")), std::ptrdiff_t{6});
        NT_VERIFY(std::ranges::contains(store.pendingReads, std::pair<std::string, int>{priority.string(), 256}));
        NT_VERIFY(std::ranges::contains(store.pendingReads, std::pair<std::string, int>{"", 512}));
        NT_VERIFY(std::ranges::contains(store.pendingReads, std::pair<std::string, int>{"", 1}));
        NT_VERIFY(store.countReads > 0);
        NT_COMPARE(store.submittedRuns.at(1).rootPath, root.string());
        NT_COMPARE(store.submittedRuns.at(1).rootId, 43);
        NT_COMPARE(store.submittedRuns.at(1).kind, ScanStore::Kind::Directory);
        NT_COMPARE(store.submittedRuns.at(3).kind, ScanStore::Kind::MetadataFill);
        NT_VERIFY(std::get<0>(finished.last()).drained);

        const mode_t permissions = statPath(priority).mode;
        NT_COMPARE(::chmod(priority.c_str(), 0), 0);
        const auto restore = nt::makeScopeGuard([&] { (void)::chmod(priority.c_str(), permissions); });
        store.events.clear();
        scan();
        NT_VERIFY(std::get<0>(finished.last()).enumerationIncomplete);
        NT_COMPARE(std::get<0>(finished.last()).enumerated, 1);
        NT_VERIFY(!std::ranges::contains(store.events, std::string("missing")));
        NT_VERIFY(store.stamp.find("could not be read") != std::string::npos);
        NT_COMPARE(::chmod(priority.c_str(), permissions), 0);

        store.events.clear();
        const auto aside = m_state->filePath("aside");
        std::error_code ec;
        std::filesystem::rename(priority, aside, ec);
        NT_VERIFY(!ec);
        scan();
        NT_COMPARE(std::count(store.events.begin(), store.events.end(), std::string("missing")), std::ptrdiff_t{1});
        NT_COMPARE(std::count_if(store.rows.cbegin(), store.rows.cend(), [](const auto &row) { return row.second.missing; }),
                   std::ptrdiff_t{260});
        std::filesystem::rename(aside, priority, ec);
        NT_VERIFY(!ec);
        store.events.clear();
        scan();
        NT_COMPARE(store.events, (std::vector<std::string>{"begin", "present", "present", "stamp", "finished", "end"}));
        NT_COMPARE(store.presenceSizes, (std::vector<std::size_t>{256, 4}));
        NT_COMPARE(store.peakOutstanding, 1);
        NT_COMPARE(store.archivedTags, 261);

        std::filesystem::rename(root, aside, ec);
        NT_VERIFY(!ec);
        NT_VERIFY(std::filesystem::create_directories(root, ec) || std::filesystem::is_directory(root));
        store.events.clear();
        scan();
        NT_VERIFY(std::get<0>(finished.last()).enumerationIncomplete);
        NT_VERIFY(store.stamp.find("no audio files") != std::string::npos);
        NT_COMPARE(store.events, (std::vector<std::string>{"begin", "stamp", "finished", "end"}));

        store.refuseRead = true;
        store.events.clear();
        scan();
        NT_VERIFY(std::get<0>(finished.last()).error.find("selected reader refused") != std::string::npos);
        NT_VERIFY(store.stamp.find("selected reader refused") != std::string::npos);
        NT_COMPARE(store.rootReads, 7);
        NT_COMPARE(store.fingerprintReads.load(), 7);
        NT_COMPARE(countTracks("1"), 0);
    }

    // A rejected availability batch retains its old state and issues no receipt.
    // A root stamp refusal also reaches the caller before completion.
    void availabilityAndStampRefusalsAreReported()
    {
        const auto root = m_state->filePath("refusals");
        const auto paths = writeFiles(root, 2);
        NT_COMPARE(paths.size(), std::size_t{2});
        auto &db = *m_core->database();
        for (const auto &path : paths) NT_VERIFY(db.upsertTrack(knownTrack(path, statPath(path).size)));
        NT_VERIFY(db.saveScanRoot(ScanRoot{.path = root.string()}));
        const std::string target = paths.front();
        const auto aside = m_state->filePath("away.wav");
        nt::SignalSpy finished(m_service->finished);
        nt::SignalSpy missing(m_service->tracksMarkedMissing);
        nt::SignalSpy present(m_service->tracksMarkedPresent);
        const auto scan = [&] {
            const auto previous = finished.size();
            m_runtime->client().post([](AppCore &core) { core.scanService()->scanEnabledSourceDirectories(); });
            NT_TRY_VERIFY_WITH_TIMEOUT(finished.size() > previous && !m_service->running(), 10000);
        };

        std::error_code ec;
        std::filesystem::rename(target, aside, ec);
        NT_VERIFY(!ec);
        NT_VERIFY(libraryConnection().exec("CREATE TRIGGER refuse_absence BEFORE UPDATE OF missing ON tracks "
                                           "WHEN NEW.missing = 1 BEGIN SELECT RAISE(ABORT, 'absence refused'); END").has_value());
        scan();
        NT_VERIFY(std::get<0>(finished.last()).error.find("absence refused") != std::string::npos);
        NT_COMPARE(missing.size(), std::size_t{0});
        NT_VERIFY(!db.trackForPath(target).missing);
        NT_VERIFY(libraryConnection().exec("DROP TRIGGER refuse_absence").has_value());

        scan();
        NT_COMPARE(missing.size(), std::size_t{1});
        NT_VERIFY(db.trackForPath(target).missing);
        std::filesystem::rename(aside, target, ec);
        NT_VERIFY(!ec);
        NT_VERIFY(libraryConnection().exec("CREATE TRIGGER refuse_presence BEFORE UPDATE OF missing ON tracks "
                                           "WHEN NEW.missing = 0 BEGIN SELECT RAISE(ABORT, 'presence refused'); END").has_value());
        scan();
        NT_VERIFY(std::get<0>(finished.last()).error.find("presence refused") != std::string::npos);
        NT_COMPARE(present.size(), std::size_t{0});
        NT_VERIFY(db.trackForPath(target).missing);
        NT_VERIFY(libraryConnection().exec("DROP TRIGGER refuse_presence").has_value());
        scan();
        NT_COMPARE(present.size(), std::size_t{1});
        NT_VERIFY(!db.trackForPath(target).missing);

        NT_VERIFY(libraryConnection().exec("CREATE TRIGGER refuse_stamp BEFORE UPDATE ON scan_roots "
                                           "BEGIN SELECT RAISE(ABORT, 'stamp refused'); END").has_value());
        scan();
        NT_VERIFY(std::get<0>(finished.last()).error.find("stamp refused") != std::string::npos);
        NT_VERIFY(libraryConnection().exec("DROP TRIGGER refuse_stamp").has_value());
    }

    // The playlist write can fail after a real library commit. An ordinary retry
    // repairs both occurrences, without replaying a library receipt or a user edit.
    void repairsPlaylistAvailabilityAfterRefusal()
    {
        const auto root = m_state->filePath("Music");
        const auto aside = m_state->filePath("away.wav");
        const auto paths = writeFiles(root, 2);
        NT_COMPARE(paths.size(), std::size_t{2});
        const std::string target = paths.front();
        auto &db = *m_core->database();
        auto &playlists = *m_core->playlistDatabase();

        nt::SignalSpy finished(m_service->finished);
        nt::SignalSpy missing(m_service->tracksMarkedMissing);
        nt::SignalSpy present(m_service->tracksMarkedPresent);
        nt::SignalSpy tags(m_service->tracksCommitted);
        std::vector<std::string> receipts;
        auto plConn = m_service->playlistsChanged.connectScoped([&] { receipts.emplace_back("playlist"); });
        auto finConn = m_service->finished.connectScoped([&](const ScanOutcome &) { receipts.emplace_back("finished"); });
        const auto scan = [&] {
            finished.clear();
            receipts.clear();
            m_runtime->client().post([rootStr = root.string()](AppCore &core) { core.scanService()->startScan(rootStr); });
            NT_TRY_VERIFY_WITH_TIMEOUT(!finished.empty() && !m_service->running(), 10000);
            NT_VERIFY(m_runtime->drain());
        };
        scan();
        const auto outcome = [&]() -> const ScanOutcome & { return finished.arg<0>(0); };
        const auto stored = db.trackForPath(target);
        NT_VERIFY(!stored.path.empty());
        NT_COMPARE(outcome().error, std::string());
        m_core->player()->appendTracks({stored, db.trackForPath(paths.back()), stored});
        const auto *player = m_runtime->client().player();
        NT_TRY_COMPARE(player->queue().size(), std::size_t{3});
        tags.clear();

        const auto playlist = playlists.createPlaylist("Repeated tracks");
        const PlaylistItem repeat{.trackPath = target};
        const auto ids = playlists.appendItems(playlist, {repeat, repeat, repeat});
        NT_COMPARE(ids.size(), std::size_t{3});

        PlaylistDatabase editor("lease-playlist-availability");
        NT_VERIFY2(editor.open(m_core->playlistDatabasePath()), editor.lastError());
        auto faultDb = muzaiten::native::SqliteDb::open(std::filesystem::path(m_core->playlistDatabasePath()));
        NT_VERIFY(faultDb.has_value());
        const auto faultExec = [&](std::string_view statement) { return faultDb->exec(statement).has_value(); };
        const std::string_view refuse =
            "CREATE TRIGGER refuse_presence BEFORE UPDATE OF scan_missing ON playlist_items "
            "BEGIN SELECT RAISE(ABORT, 'playlist availability refused'); END";
        const std::string_view accept = "DROP TRIGGER refuse_presence";
        const auto statuses = [&] {
            std::vector<PlaylistItemStatus> result;
            for (const auto &item : playlists.items(playlist)) result.push_back(item.status);
            return result;
        };
        using Status = PlaylistItemStatus;
        const std::vector<Status> matched{Status::Matched, Status::Matched, Status::Matched};
        const std::vector<Status> allMissing{Status::Missing, Status::Missing, Status::Missing};
        const std::vector<Status> restored{Status::Matched, Status::Matched, Status::Missing};
        const std::vector<std::string> playlistThenFinished{"playlist", "finished"};
        const std::vector<std::string> onlyFinished{"finished"};

        std::error_code ec;
        std::filesystem::rename(target, aside, ec);
        NT_VERIFY(!ec);
        NT_VERIFY(faultExec(refuse));
        scan();
        NT_VERIFY(outcome().error.find("playlist availability refused") != std::string::npos);
        NT_VERIFY(db.trackForPath(target).missing);
        NT_COMPARE(missing.size(), std::size_t{1});
        NT_COMPARE(receipts, onlyFinished);
        NT_COMPARE(statuses(), matched);
        NT_TRY_VERIFY(player->queue().at(0).missing && player->queue().at(2).missing);

        NT_VERIFY(faultExec(accept));
        scan();
        NT_COMPARE(outcome().error, std::string());
        NT_COMPARE(statuses(), allMissing);
        NT_COMPARE(receipts, playlistThenFinished);
        NT_COMPARE(missing.size(), std::size_t{1});

        std::filesystem::rename(aside, target, ec);
        NT_VERIFY(!ec);
        NT_VERIFY(faultExec(refuse));
        scan();
        NT_VERIFY(outcome().error.find("playlist availability refused") != std::string::npos);
        NT_VERIFY(!db.trackForPath(target).missing);
        NT_COMPARE(present.size(), std::size_t{1});
        NT_COMPARE(statuses(), allMissing);
        NT_COMPARE(receipts, onlyFinished);
        NT_TRY_VERIFY(!player->queue().at(0).missing && !player->queue().at(2).missing);

        NT_VERIFY(faultExec(accept));
        auto item = playlists.items(playlist).at(0);
        item.comment = "Keep the comment on the recovered occurrence";
        NT_VERIFY(editor.updateItem(item));
        auto retargeted = playlists.items(playlist).at(2);
        retargeted.trackPath = paths.back();
        NT_VERIFY(editor.updateItem(retargeted));
        scan();
        NT_COMPARE(outcome().error, std::string());
        NT_COMPARE(outcome().skipped, 2);
        NT_COMPARE(statuses(), restored);
        NT_COMPARE(receipts, playlistThenFinished);
        NT_COMPARE(present.size(), std::size_t{1});
        NT_VERIFY(tags.empty());
        NT_COMPARE(db.trackForPath(target).fileMtime, stored.fileMtime);
        const auto recovered = playlists.items(playlist);
        NT_COMPARE(recovered.at(0).comment, item.comment);
        NT_COMPARE(recovered.at(2).trackPath, retargeted.trackPath);
        for (std::size_t i = 0; i < ids.size(); ++i) {
            NT_COMPARE(recovered.at(i).id, ids.at(i));
            NT_COMPARE(recovered.at(i).ordinal, static_cast<int>(i));
        }
        scan();
        NT_COMPARE(receipts, onlyFinished);

        // A newer disappearance wins over a previously refused restoration.
        std::filesystem::rename(target, aside, ec);
        NT_VERIFY(!ec);
        scan();
        NT_COMPARE(statuses(), allMissing);
        std::filesystem::rename(aside, target, ec);
        NT_VERIFY(!ec);
        NT_VERIFY(faultExec(refuse));
        scan();
        NT_VERIFY(outcome().error.find("playlist availability refused") != std::string::npos);
        std::filesystem::rename(target, aside, ec);
        NT_VERIFY(!ec);
        NT_VERIFY(faultExec(accept));
        scan();
        NT_COMPARE(outcome().error, std::string());
        NT_VERIFY(db.trackForPath(target).missing);
        NT_COMPARE(statuses(), allMissing);
        NT_COMPARE(receipts, onlyFinished);

        // A changed return can still refresh metadata before repairing the
        // playlist on the retry, even though availability already committed.
        std::filesystem::rename(aside, target, ec);
        NT_VERIFY(!ec);
        NT_VERIFY(setMtimeSecs(target, statPath(target).mtimeSecs + 8));
        NT_VERIFY(faultExec(refuse));
        scan();
        NT_VERIFY(outcome().error.find("playlist availability refused") != std::string::npos);
        NT_VERIFY(faultExec(accept));
        scan();
        NT_COMPARE(outcome().error, std::string());
        NT_COMPARE(outcome().indexed, 1);
        NT_COMPARE(tags.size(), std::size_t{1});
        NT_COMPARE(statuses(), restored);
        NT_COMPARE(receipts, playlistThenFinished);
    }

private:
    bool writeWav(const std::filesystem::path &path)
    {
        std::vector<std::uint8_t> wav;
        wav.reserve(108);
        appendBytes(wav, "RIFF");
        appendLe32(wav, 100);
        appendBytes(wav, "WAVEfmt ");
        appendLe32(wav, 16);
        appendLe16(wav, 1);
        appendLe16(wav, 2);
        appendLe32(wav, 44100);
        appendLe32(wav, 176400);
        appendLe16(wav, 4);
        appendLe16(wav, 16);
        appendBytes(wav, "data");
        appendLe32(wav, 64);
        wav.insert(wav.end(), 64, 0);
        return nt::writeFile(path, wav);
    }

    std::vector<std::string> writeAlbum(const std::filesystem::path &root, int count)
    {
        return writeFiles(root / "Artist/Album", count);
    }

    std::vector<std::string> writeFiles(const std::filesystem::path &directory, int count)
    {
        std::vector<std::string> paths;
        std::error_code ec;
        std::filesystem::create_directories(directory, ec);
        if (ec) return {};
        char buf[16];
        for (int i = 0; i < count; ++i) {
            std::snprintf(buf, sizeof(buf), "%04d.wav", i);
            const auto path = directory / buf;
            if (!writeWav(path)) return {};
            paths.push_back(path.string());
        }
        return paths;
    }

    int countTracks(std::string_view where) const
    {
        auto query = libraryConnection().prepare("SELECT COUNT(*) FROM tracks WHERE " + std::string(where));
        if (!query) return -1;
        auto row = query->step();
        if (!row || !*row) return -1;
        return query->columnInt(0);
    }

    void startObserver(bool holdFill)
    {
        m_outcomes.clear();
        m_notices.clear();
        m_finishedConn.disconnect();
        m_noticeConn.disconnect();
        m_finishedConn = m_runtime->client().scanFinished.connectScoped([this](const ScanOutcome &outcome) {
            m_outcomes.push_back(outcome);
        });
        m_noticeConn = m_runtime->host().notice.connectScoped([this](const std::string &message, int) {
            if (!message.empty()) m_notices.push_back(message);
        });
        m_runtime->client().post([holdFill](AppCore &core) {
            core.scanService()->setLocalSource(!holdFill);
            if (!holdFill) core.scanService()->pumpMetadataFill();
        });
        NT_VERIFY(m_runtime->drain());
    }

    muzaiten::native::SqliteDb &libraryConnection() const
    {
        return m_core->database()->sqliteDb();
    }

    Track knownTrack(const std::filesystem::path &path, std::int64_t size) const
    {
        const auto info = statPath(path);
        Track track;
        track.path = path.string();
        track.parentDir = path.parent_path().string();
        track.filename = path.filename().string();
        track.title = path.stem().string();
        track.fileSize = size;
        track.fileMtime = info.exists ? info.mtimeSecs : 1;
        return track;
    }

    void submitScan(const std::filesystem::path &root)
    {
        m_runtime->client().post([rootStr = root.string()](AppCore &core) { core.scanService()->startScan(rootStr); });
        NT_VERIFY(m_runtime->drain());
    }

    void submitRoots(const std::vector<ScanRoot> &roots)
    {
        m_runtime->client().post([roots](AppCore &core) { core.scanService()->scanSourceRoots(roots); });
        NT_VERIFY(m_runtime->drain());
    }

    std::unique_ptr<nt::TempDir> m_state;
    std::vector<nt::ScopedEnv> m_envGuards;
    std::unique_ptr<nt::RuntimeFixture> m_runtime;
    AppCore *m_core = nullptr;
    ScanService *m_service = nullptr;
    std::vector<ScanOutcome> m_outcomes;
    std::vector<std::string> m_notices;
    muzaiten::native::ScopedConnection m_finishedConn;
    muzaiten::native::ScopedConnection m_noticeConn;
};

NT_MAIN(ScanDeliveryTest)
