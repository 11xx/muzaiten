#pragma once

#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "app/AppPaths.h"
#include "app/StoreFile.h"
#include "app/StoreGeneration.h"
#include "core/MetadataBlob.h"
#include "core/ScanReadWitness.h"
#include "core/Track.h"
#include "db/Database.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "domain/binding/FileContentProof.h"
#include "musicdata/TypeId.h"
#include "native/BinaryStream.h"
#include "projections/CatalogueCompiler.h"
#include "scanner/FileTagCapture.h"
#include "search/SearchSource.h"
#include "search/SearchWorker.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace search_fixture {

namespace domain = muzaiten::domain;
namespace binding = muzaiten::domain::binding;
namespace md = muzaiten::musicdata;
using muzaiten::projections::CatalogueRegistry;
using muzaiten::projections::CatalogueSnapshot;

inline bool writeToneWav(const std::filesystem::path &path, std::int16_t sample)
{
    muzaiten::native::BinaryWriter out;
    constexpr std::uint32_t rate = 44100;
    constexpr std::uint32_t frames = rate / 5;
    constexpr std::uint32_t bytes = frames * 4;
    out.writeBytes("RIFF", 4);
    out.writeLe32(36 + bytes);
    out.writeBytes("WAVEfmt ", 8);
    out.writeLe32(16);
    out.writeLe16(1);
    out.writeLe16(2);
    out.writeLe32(rate);
    out.writeLe32(rate * 4);
    out.writeLe16(4);
    out.writeLe16(16);
    out.writeBytes("data", 4);
    out.writeLe32(bytes);
    for (std::uint32_t i = 0; i < frames * 2; ++i) {
        out.writeLe16(static_cast<std::uint16_t>((i & 2u) ? sample : -sample));
    }
    return nt::writeFile(path, out.bytes());
}

// A Core store with two scanned songs and no ratings.
struct Fixture {
    nt::TempDir temp{"muzaiten-stored-ratings-"};
    nt::ScopedEnv env{"MUZAITEN_STATE_ROOT", (std::filesystem::path(temp.pathString()) / "profile").string()};
    std::filesystem::path music = std::filesystem::path(temp.pathString()) / "music";
    std::string aurora = (music / "aurora.wav").string();
    std::string borealis = (music / "borealis.wav").string();
    AppPaths::Profile profile = AppPaths::resolveProfile();
    std::shared_ptr<const domain::CorePath> core;
    std::unique_ptr<domain::DomainCoordinator> owner;
    std::string libraryDb;

    ~Fixture() { closeStore(); }

    void closeStore()
    {
        if (!owner) return;
        bool stopped = false;
        owner->close([&] { stopped = true; });
        (void)nt::waitFor([&] { return stopped; }, 10000);
        owner.reset();
    }

    domain::CoreResult<domain::CoreCommandOutcome> submit(decltype(domain::CoreCommand::body) body,
                                                          std::string_view kind = "cmd")
    {
        std::optional<domain::CoreResult<domain::CoreCommandOutcome>> out;
        const auto request = owner->submit(owner->aliveToken(),
            domain::CoreCommand{md::TypeId::mint(kind).format(), std::move(body), {}},
            [&](auto result) { out = std::move(result); });
        if (!request) return std::unexpected(request.error());
        if (!nt::waitFor([&] { return out.has_value(); }, 10000))
            return std::unexpected(domain::CoreError{domain::CoreErrorCode::Busy, "Command timed out"});
        return std::move(*out);
    }

    void scan(const domain::FileScanToken &token, const std::string &path, const std::string &title,
              const std::string &album = "Night Sky")
    {
        const auto witness = scanPathWitness(path);
        NT_VERIFY(witness.has_value());
        const std::string name = std::filesystem::path(path).filename().string();
        const auto placed = submit(domain::UpdateFilePlacements{token,
            {ScanFileChange{name, std::nullopt, witness->signature, false}}});
        NT_VERIFY2(placed.has_value(), placed ? "" : placed.error().detail);

        MetadataBlob::FullMetadata metadata;
        metadata.tags.emplace("TITLE", std::vector<std::string>{title});
        metadata.tags.emplace("ARTIST", std::vector<std::string>{"Northern Lights"});
        metadata.tags.emplace("ALBUM", std::vector<std::string>{album});
        metadata.rawRatingFields = true;
        const auto encoded = MetadataBlob::encode(metadata);
        Track track;
        track.path = path;
        track.codec = "PCM";
        track.fileSize = witness->signature.size;
        track.fileMtime = witness->signature.mtimeSeconds;
        track.durationMs = 200;
        track.bitrateKbps = 1411;
        track.sampleRateHz = 44100;
        track.channels = 2;
        track.bitDepth = 16;
        track.fullMetadataBlob = encoded.data;
        track.fullMetadataRawSize = encoded.rawSize;

        const auto root = binding::FileContentProof::observeRoot(music.string());
        NT_VERIFY(root.has_value());
        const domain::PendingFileRead pending{
            {token, name, placed->filePlacements.front(), witness->signature}, path};
        std::atomic_uint64_t bytesRead{0};
        const auto proof = binding::FileContentProof::read(pending, *witness, track, bytesRead, {});
        NT_VERIFY(proof != nullptr);
        const auto captured = submit(domain::CompleteFileCapture{pending.target, *witness,
            muzaiten::scanner::fileTagCaptureFromTrack(track), proof, root});
        NT_VERIFY2(captured.has_value(), captured ? "" : captured.error().detail);
    }

    void open()
    {
        std::filesystem::create_directories(music);
        std::filesystem::create_directories(profile.data);
        NT_VERIFY(writeToneWav(aurora, 1200));
        NT_VERIFY(writeToneWav(borealis, 2400));

        libraryDb = (std::filesystem::path(profile.data) / "library.sqlite").string();
        Database config("stored-ratings-config");
        NT_VERIFY2(config.open(libraryDb), config.lastError());

        const auto generation = domain::GenerationId::mint();
        const auto historyPath = domain::HistoryPath::checked(profile, generation);
        NT_VERIFY(historyPath.has_value());
        core = std::make_shared<const domain::CorePath>(historyPath->corePath());
        std::optional<domain::CoreResult<void>> ready;
        owner = std::make_unique<domain::DomainCoordinator>(*historyPath, domain::DomainOpen::InitializePair,
            [&](auto value) { ready = std::move(value); });
        NT_VERIFY(nt::waitFor([&] { return ready.has_value(); }, 10000));
        NT_VERIFY2(ready->has_value(), ready->has_value() ? "" : ready->error().detail);

        const auto begun = submit(domain::BeginFileScan{music.string()});
        NT_VERIFY2(begun.has_value() && begun->fileScan.has_value(), begun ? "" : begun.error().detail);
        scan(*begun->fileScan, aurora, "Aurora");
        scan(*begun->fileScan, borealis, "Borealis");
        const auto finished = submit(
            domain::FinishFileScan{*begun->fileScan, true, ScanRootAvailability::Available, {}});
        NT_VERIFY2(finished.has_value(), finished ? "" : finished.error().detail);
    }

    void rate(const std::string &path, std::optional<unsigned> score)
    {
        const auto store = domain::CoreStore::open(*core);
        NT_VERIFY(store.has_value());
        const auto selected = store->ratingSelection(path);
        NT_VERIFY(selected.has_value() && selected->has_value());
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const auto edited = submit(domain::EditLocalRating{**selected, now, domain::RatingEdit{score}}, "edit");
        NT_VERIFY2(edited.has_value(), edited ? "" : edited.error().detail);
    }

    std::string stamp() const
    {
        Database config("stored-ratings-stamp");
        NT_VERIFY2(config.openReadOnly(libraryDb), config.lastError());
        const auto store = domain::CoreStore::open(*core);
        NT_VERIFY(store.has_value());
        return muzaiten::projections::buildCatalogueStamp(config, *core, *store);
    }

    std::string indexPath() const { return muzaiten::projections::catalogueProjectionPath(*core); }

    // The rating of a song in the index file, as another process would read it.
    std::optional<int> savedRating(const std::string &path) const
    {
        const auto snapshot = CatalogueSnapshot::open(indexPath(), {});
        if (!snapshot) return std::nullopt;
        const auto row = snapshot->findFirstTrackByPath(path);
        if (!row) return std::nullopt;
        return snapshot->tracks()[*row].effectiveRating;
    }
};

// One run of the player, from opening Search until it closes.
class SearchSession {
public:
    explicit SearchSession(const Fixture &fixture)
        : m_worker(StoreGeneration::select().inputFile(fixture.libraryDb), {}, fixture.core)
    {
        m_worker.indexLoaded.connect([this](int) { m_loaded = true; });
        m_worker.cacheDecision.connect(
            [this](const std::string &reason, std::int64_t) { m_decision = reason; });
        m_worker.indexError.connect([this](const std::string &error) { m_error = error; });
        m_worker.cacheWriteFinished.connect([this](bool) { ++m_writes; });
        m_worker.resultsReady.connect(
            [this](std::uint64_t id, const std::vector<Search::ScoredResult> &results, int, int) {
                m_titles.clear();
                for (const auto &result : results) m_titles.push_back(result.rec.title);
                std::ranges::sort(m_titles);
                m_answered = id;
            });
        load();
    }

    void load()
    {
        m_loaded = false;
        m_worker.buildIndex();
        NT_VERIFY2(nt::waitFor([&] { return m_loaded || !m_error.empty(); }, 10000), m_error);
        NT_COMPARE(m_error, std::string());
    }

    std::vector<std::string> find(const std::string &query)
    {
        m_worker.submitQuery(++m_query, query, false);
        NT_VERIFY(nt::waitFor([&] { return m_answered == m_query; }, 10000));
        return m_titles;
    }

    bool waitForWrites(int count) { return nt::waitFor([&] { return m_writes >= count; }, 10000); }
    const std::string &decision() const { return m_decision; }
    Search::SearchWorker &worker() { return m_worker; }

private:
    std::string m_decision, m_error;
    std::vector<std::string> m_titles;
    std::uint64_t m_query = 0, m_answered = 0;
    int m_writes = 0;
    bool m_loaded = false;
    Search::SearchWorker m_worker; // stops first
};

using Titles = std::vector<std::string>;

} // namespace search_fixture
