#include "ProcessCoordinator.h"

#include "domain/Checkpoint.h"
#include "domain/CheckpointRestore.h"
#include "musicdata/DocumentTraversal.h"
#include "musicdata/Framing.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "musicdata/Twin.h"

#include "native/EventLoop.h"
#include "native/Json.h"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <semaphore>
#include <span>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;
using enum RecordKind;

namespace {

constexpr auto recordingId = "recording_00000000000000000000000001";
constexpr auto secondRecording = "recording_00000000000000000000000002";
constexpr auto fileId = "file_00000000000000000000000001";
constexpr auto linkA = "link_00000000000000000000000001";
constexpr auto linkB = "link_00000000000000000000000002";
constexpr auto actor = "origin_00000000000000000000000001";

void require(bool condition, const char *detail)
{
    if (!condition) throw std::runtime_error(detail);
}

template<class T>
T take(CoreResult<T> value)
{
    if (!value) throw value.error();
    if constexpr (!std::is_void_v<T>) return std::move(*value);
}

std::string toHex(std::span<const std::uint8_t> bytes)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const std::uint8_t b : bytes) {
        out.push_back(kHex[(b >> 4) & 0x0F]);
        out.push_back(kHex[b & 0x0F]);
    }
    return out;
}

std::vector<std::uint8_t> fromHex(std::string_view hex)
{
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    std::vector<std::uint8_t> out;
    out.reserve(hex.size() / 2);
    int high = -1;
    for (const char c : hex) {
        const int v = nibble(c);
        if (v < 0) continue;
        if (high < 0) {
            high = v;
        } else {
            out.push_back(static_cast<std::uint8_t>((high << 4) | v));
            high = -1;
        }
    }
    return out;
}

template<class T, class Start>
CoreResult<T> await(Start start)
{
    auto &loop = muzaiten::native::EventLoop::requireCurrent();
    std::optional<CoreResult<T>> result;
    start([&](CoreResult<T> value) {
        result.emplace(std::move(value));
        loop.wakeup();
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(180'000);
    while (!result) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) break;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        loop.runOnce(static_cast<int>(std::min<long long>(remaining, 50)));
    }
    require(result.has_value(), "Checkpoint fixture timed out");
    return std::move(*result);
}

template<class T, class Command>
T submit(DomainCoordinator &owner, Command command)
{
    return take(await<T>([&](auto done) { take(owner.submit(owner.aliveToken(), std::move(command), std::move(done))); }));
}

Value number(std::uint64_t n) { return {n}; }

CatalogueItem recording(std::string_view id, std::string_view title = {})
{
    auto value = object();
    setMember(value, "id", stringValue(id));
    if (title.empty())
        setMember(value, "title", withholding("public"));
    else
        setMember(value, "title", stringValue(title));
    return {Recording, encodeRecord(value)};
}

CatalogueItem file()
{
    auto body = object();
    setMember(body, "id", stringValue(fileId));
    setMember(body, "locator", stringValue("file:///synthetic/not-present.flac"));
    return {File, encodeRecord(body)};
}

CatalogueItem metadata(std::string_view id, std::string_view title, std::uint64_t observed)
{
    auto value = object();
    setMember(value, "id", stringValue(id));
    setMember(value, "subject", stringValue(recordingId));
    setMember(value, "kind", stringValue("private-metadata/1"));
    setMember(value, "class", stringValue("private"));
    setMember(value, "method", stringValue("observed"));
    setMember(value, "origin", stringValue(actor));
    setMember(value, "at", number(observed));
    setMember(value, "attribution", object());
    auto source = object();
    setMember(source, "file", stringValue(fileId));
    auto fields = object();
    setMember(fields, "title", stringValue(title));
    auto observation = object();
    setMember(observation, "source", std::move(source));
    setMember(observation, "fields", std::move(fields));
    setMember(value, "value", std::move(observation));
    return {Evidence, encodeRecord(value)};
}

CatalogueItem claim(std::string_view id, std::string_view parent)
{
    auto body = object();
    setMember(body, "id", stringValue(id));
    setMember(body, "at", number(100));
    setMember(body, "origin", stringValue(actor));
    setMember(body, "relation", stringValue("same-as"));
    setMember(body, "from", stringValue(recordingId));
    setMember(body, "to", stringValue(secondRecording));
    setMember(body, "state", stringValue("candidate"));
    Value::Array parents;
    parents.push_back(stringValue(parent));
    setMember(body, "supersedes", Value{std::move(parents)});
    return {Link, encodeRecord(body)};
}

CoreCommand admit(std::string command, std::vector<CatalogueItem> items)
{
    AdmitCatalogue batch;
    batch.records = std::move(items);
    return {std::move(command), std::move(batch), {}};
}

CoreCommandOutcome edit(DomainCoordinator &owner, std::string id, auto body)
{
    return submit<CoreCommandOutcome>(owner, CoreCommand{std::move(id), std::move(body), {}});
}

PlaylistOccurrenceInput occurrence(std::string_view title, bool resolved)
{
    auto body = object();
    auto display = object();
    setMember(display, "title", stringValue(title));
    setMember(body, "display", std::move(display));
    setMember(body, "status", stringValue(resolved ? "resolved" : "missing"));
    setMember(body, "recording", resolved ? stringValue(recordingId) : Value{});
    auto fields = object();
    setMember(fields, "org.muzaiten.cue-in-ms", number(1234));
    setMember(body, "extensions", std::move(fields));
    return {encodeRecord(body)};
}

ListenCommand listen(std::uint64_t t)
{
    auto at = object();
    setMember(at, "utc", number(t));
    setMember(at, "precision", stringValue("millisecond"));
    setMember(at, "anchor", stringValue("start"));
    return {.id = TypeId::mint("listen").format(), .recording = recordingId,
        .at = encodeRecord(at), .source = {}, .expectedFrontier = {}, .display = {}, .occurrence = {},
        .snapshot = std::string(R"({"path":"https://synthetic.invalid/play?credential=unsafe","token":"scratch-token"})")};
}

void seed(DomainCoordinator &owner)
{
    submit<CoreCommandOutcome>(owner, admit("seed-holdings", {recording(recordingId),
        recording(secondRecording, "Unplayed and unavailable"),
        file(), metadata("evidence_00000000000000000000000001", "First private observation", 1000),
        claim(linkA, linkB), claim(linkB, linkA)}));
    const auto one = occurrence("Same recording", true);
    const auto missing = occurrence("Unavailable", false);
    const auto retired = edit(owner, "make-retired", PlaylistCommand{CreatePlaylist{
        .name = "Retire me", .description = {}, .occurrences = {one}}});
    const auto active = edit(owner, "make-active", PlaylistCommand{CreatePlaylist{
        .name = "Keep me", .description = {}, .occurrences = {one, missing, one}}});
    edit(owner, "remove-middle", PlaylistCommand{RemovePlaylistOccurrences{*active.playlistId, {active.occurrenceIds[1]}}});
    const std::vector<QueueOccurrenceInput> inputs{{{}, one}, {{}, one}, {{}, missing}};
    QueueMetadata queue{.key = "queue:current", .name = "Current queue", .currentIndex = 0, .playNextIndex = 1,
        .sourcePlaylist = {}, .sourceName = {}, .radioSession = {}};
    const auto current = edit(owner, "make-queue", QueueCommand{ReplaceCurrentQueue{queue, inputs}});
    queue.key = "queue:saved";
    queue.name = "Saved queue";
    const auto saved = edit(owner, "save-queue", QueueCommand{SaveNamedQueue{queue, inputs}});
    submit<NativeListenOutcome>(owner, listen(10));
    auto lineage = object();
    const auto history = TypeId::mint("history").format();
    setMember(lineage, "id", stringValue(history));
    setMember(lineage, "listener", stringValue(TypeId::mint("listener").format()));
    setMember(lineage, "kind", stringValue("native"));
    auto archived = object();
    const auto command = listen(11);
    setMember(archived, "id", stringValue(command.id));
    setMember(archived, "at", decodeRecord(command.at));
    setMember(archived, "history", stringValue(history));
    setMember(archived, "origin", stringValue(actor));
    setMember(archived, "recording", stringValue(recordingId));
    setMember(archived, "witness", stringValue("native-player"));
    setMember(archived, "occurrence", stringValue(active.occurrenceIds.front()));
    AdmitCatalogue corroboration;
    corroboration.records.push_back(recording(recordingId));
    const auto stored = submit<CrossStoreOutcome>(owner, CrossStoreCommand{"fixture-linked-listen", {
        .catalogue = std::move(corroboration), .requiredRecording = recordingId,
        .history = {{History, encodeRecord(lineage)}, {Listen, encodeRecord(archived)}}}});
    require(stored.historyChanged && !stored.quarantine, "Cannot seed held occurrence witness");
    submit<void>(owner, HistoryRuntimeRecord{"fixture-play-event", "play-event/1",
        std::string(R"({"started_at":10,"track":{"title":"Retained","path":"https://synthetic.invalid/live?token=redacted"},"token":"fixture-live-token"})")});
    std::cout << *retired.playlistId << '\n' << *active.playlistId << '\n'
        << *current.playlistId << '\n' << *saved.playlistId << '\n';
}

void mutate(DomainCoordinator &owner, std::string_view playlist)
{
    const auto disclose = admit("disclose-title", {recording(recordingId, "Disclosed title"),
        metadata("evidence_00000000000000000000000002", "Second private observation", 3000)});
    submit<CoreCommandOutcome>(owner, disclose);
    require(submit<CoreCommandOutcome>(owner, disclose).replayed, "Retry did not return original disclosure");
    edit(owner, "retire-playlist", PlaylistCommand{UpdatePlaylist{std::string(playlist), {}, {}, true}});
    edit(owner, "retire-queue", QueueCommand{RemoveQueueSnapshots{{"queue:saved"}}});
    edit(owner, "update-cursor", QueueCommand{UpdateQueueCursor{"queue:current", 1, 3}});
    edit(owner, "grant-trust", SetOriginTrust{actor, UserTrust::Grant});
}

CheckpointOutcome concurrent(DomainCoordinator &owner, const std::filesystem::path &directory,
    std::string_view mode)
{
    auto &mainLoop = muzaiten::native::EventLoop::requireCurrent();
    std::binary_semaphore resume{0};
    std::chrono::steady_clock::time_point start;
    int acknowledgements = 0;
    std::optional<CoreError> writerError;
    std::filesystem::path inaccessible;
    std::optional<DomainRequest> request;
    CheckpointLimits limits;
    if (mode == "time-limit") limits.pinnedTime = std::chrono::milliseconds(0);
    if (mode == "wal-limit") limits.walGrowthBytes = 512 * 1024;
    if (mode == "memory-limit") limits.verifierBytes = 1;
    if (mode == "standard-limit") limits.verifierBytes = 128ULL << 20;
    if (mode == "scratch-limit") limits.scratchBytes = 4 * 1024;
    if (mode == "byte-limit") limits.serializedBytes = 0;
    auto outcome = await<CheckpointOutcome>([&](auto done) {
        request = take(checkpoint(owner, owner.aliveToken(), directory, CheckpointMode::Advance, std::move(done), limits,
            [&](CheckpointPhase phase) {
                if (mode == "sync-error" && phase == CheckpointPhase::ManifestVisible) {
                    for (const auto &entry : std::filesystem::directory_iterator(directory)) {
                        if (!entry.path().filename().string().starts_with("localgen_")) continue;
                        inaccessible = entry.path();
                        using std::filesystem::perms;
                        std::filesystem::permissions(inaccessible, perms::owner_exec);
                        break;
                    }
                }
                if (mode == "disk-limit" && phase == CheckpointPhase::SegmentDurable) {
                    std::signal(SIGXFSZ, SIG_IGN);
                    struct rlimit fileLimit{0, 0};
                    require(::setrlimit(RLIMIT_FSIZE, &fileLimit) == 0, "Cannot inject a full destination");
                }
                if (phase != CheckpointPhase::Pinned || (mode != "race" && mode != "wal-limit" && mode != "cancel")) return;
                mainLoop.post([&] {
                    start = std::chrono::steady_clock::now();
                    if (mode == "cancel") {
                        request->cancel();
                        resume.release();
                        return;
                    }
                    const auto acknowledged = [&](auto reply) {
                        if (!reply) writerError = reply.error();
                        if (++acknowledgements != 2) return;
                        const auto waited = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - start).count();
                        std::cout << "writer_ack_us " << waited << '\n';
                        resume.release();
                    };
                    std::vector<CatalogueItem> rows;
                    if (mode == "wal-limit") {
                        for (int i = 0; i < 48; ++i) {
                            const std::string title(56 * 1024, 'X');
                            rows.push_back(recording(TypeId::mint("recording").format(), title));
                        }
                    } else {
                        rows.push_back(recording("recording_00000000000000000000000003", "Concurrent edit"));
                    }
                    const auto command = mode == "wal-limit" ? "concurrent-wal-grow" : "concurrent-append";
                    take(owner.submit(owner.aliveToken(), admit(command, std::move(rows)), acknowledged));
                    take(owner.submit(owner.aliveToken(), listen(20), acknowledged));
                });
                require(resume.try_acquire_for(std::chrono::seconds(15)), "Paired writer did not complete while snapshots were pinned");
            }));
    });
    if (writerError) throw *writerError;
    if (mode == "race") return take(std::move(outcome));
    if (mode == "sync-error") {
        require(!inaccessible.empty(), "Did not reach the manifest sync");
        std::filesystem::permissions(inaccessible, std::filesystem::perms::owner_all);
        require(!outcome && outcome.error().code == CoreErrorCode::Storage &&
            outcome.error().detail.contains("manifest is visible"), "Manifest sync uncertainty was not reported");
        return {};
    }
    const auto expected = mode == "cancel" ? CoreErrorCode::Cancelled : CoreErrorCode::ResourceRefused;
    require(!outcome && outcome.error().code == expected,
        outcome ? "Checkpoint returned false protection" : outcome.error().detail.c_str());
    std::cout << "refused " << outcome.error().detail << '\n';
    return {};
}

void seedHistory(DomainCoordinator &owner, const HistoryInstallation &meta, std::uint64_t total)
{
    const auto history = TypeId::mint("history").format();
    auto lineage = object();
    setMember(lineage, "id", stringValue(history));
    setMember(lineage, "listener", stringValue(meta.listener));
    setMember(lineage, "kind", stringValue("imported"));
    std::vector<CatalogueItem> batch{{History, encodeRecord(lineage)}};
    for (std::uint64_t n = 0; n < total; ++n) {
        auto body = object();
        auto at = object();
        setMember(at, "utc", number(1000 + n));
        setMember(at, "anchor", stringValue("start"));
        setMember(at, "precision", stringValue("millisecond"));
        setMember(body, "at", std::move(at));
        setMember(body, "id", stringValue(TypeId::mint("listen").format()));
        setMember(body, "history", stringValue(history));
        setMember(body, "recording", stringValue(recordingId));
        setMember(body, "origin", stringValue(meta.writerOrigin));
        setMember(body, "witness", stringValue("provider-row"));
        batch.push_back({Listen, encodeRecord(body)});
        if (batch.size() < 2048 && n + 1 != total) continue;
        take(await<HistoryCommit>([&](auto done) {
            take(owner.appendHistoryObservations(owner.aliveToken(), std::move(batch), std::move(done)));
        }));
        batch.clear();
    }
}

void bench(DomainCoordinator &owner, const std::filesystem::path &directory, unsigned runs)
{
    using Clock = std::chrono::steady_clock;
    std::vector<long long> samples;
    std::uint64_t sequence = 1'000'000;
    std::vector<CheckpointOutcome> completed;
    bool measure = false, pending = false;
    auto &loop = muzaiten::native::EventLoop::requireCurrent();
    muzaiten::native::AliveGuard requester;
    muzaiten::native::NativeTimer timer(loop);
    timer.setInterval(5);
    timer.onTimeout([&] {
        if (pending) return;
        const auto start = Clock::now();
        pending = true;
        take(owner.submit(requester.token(), listen(sequence++), [&, start](auto reply) {
            take(std::move(reply));
            pending = false;
            if (measure) samples.push_back(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
        }));
    });
    const auto wait = [&loop](int ms) {
        const auto deadline = Clock::now() + std::chrono::milliseconds(ms);
        while (true) {
            const auto now = Clock::now();
            if (now >= deadline) break;
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            loop.runOnce(static_cast<int>(std::min<long long>(remaining, 50)));
        }
    };
    const auto print = [&](std::string_view name) {
        require(!samples.empty(), "No writer acknowledgements");
        std::ranges::sort(samples);
        std::cout << name << " samples=" << samples.size() << " median_us=" << samples[samples.size() / 2]
            << " p99_us=" << samples[(samples.size() * 99 - 1) / 100] << " max_us=" << samples.back() << '\n';
        samples.clear();
    };
    timer.start();
    measure = true;
    wait(1000);
    print("idle");
    auto lastCompletion = Clock::now();
    for (unsigned i = 0; i < runs; ++i) {
        const auto started = Clock::now();
        auto saved = take(await<CheckpointOutcome>([&](auto done) {
            take(checkpoint(owner, owner.aliveToken(), directory, CheckpointMode::Advance, std::move(done)));
        }));
        const auto ended = Clock::now();
        require(saved.published, "Continuous mutation run did not publish a generation");
        const auto ms = [](auto span) { return std::chrono::duration_cast<std::chrono::milliseconds>(span).count(); };
        const auto &m = saved.metrics;
        std::cout << "generation " << saved.manifest.segments.back().generation
            << " duration_ms=" << ms(ended - started) << " completion_gap_ms=" << ms(ended - lastCompletion)
            << " snapshot_age_ms=" << saved.manifest.completedAtMs - saved.manifest.capturedAtMs
            << " drain_ms=" << m.drain.count() << " pin_ms=" << m.pin.count() << " snapshot_ms=" << m.snapshot.count()
            << " materialize_ms=" << m.materialize.count()
            << " verify_ms=" << m.verify.count() << " wal_bytes=" << m.walGrowthBytes
            << " scratch_bytes=" << m.scratchBytes << " decoded_bytes=" << m.decodedBytes
            << " serialized_bytes=" << m.serializedBytes << '\n';
        lastCompletion = ended;
        completed.push_back(std::move(saved));
        print("during");
    }
    timer.stop();
    const auto &lineage = completed.back().manifest.lineage;
    std::cout << lineage.installation << ' ' << lineage.coreOrigin << ' ' << lineage.historyOrigin << '\n';
}

void restoreControl(int argc, char **argv)
{
    require(argc == 11, "Expected source, destination, control, lineage, point and listener");
    const auto digest = fromHex(argv[9]);
    RestoreCheckpoint request{argv[1], argv[2], {argv[5], argv[6], argv[7]}, {argv[8], {}},
        "restore-control", argv[10]};
    require(digest.size() == request.point.digest.size(), "Expected a checkpoint digest");
    std::ranges::copy(digest, request.point.digest.begin());
    CheckpointLimits limits;
    const bool cancel = std::string_view(argv[4]) == "cancel";
    if (!cancel) limits.scratchBytes = std::stoull(argv[4]);
    const auto owner = request.destination.parent_path() / ".muzaiten-restore.owner";
    const auto result = restoreCheckpoint(request, limits, [&] {
        return cancel && std::filesystem::exists(owner);
    });
    if (result) throw std::runtime_error("Restore control unexpectedly published a destination");
    require(result.error().code == (cancel ? CoreErrorCode::Cancelled : CoreErrorCode::ResourceRefused),
        result.error().detail.c_str());
    require(!std::filesystem::exists(request.destination) && !std::filesystem::exists(owner),
        "Restore control left a partial destination");
    std::cout << result.error().detail << '\n';
}

void stripListener(const std::filesystem::path &srcNamespace, const std::filesystem::path &dstNamespace)
{
    std::ifstream manifestIn(srcNamespace / "current.cbor", std::ios::binary);
    require(manifestIn.good(), "Cannot open source checkpoint manifest");
    const Bytes manifestRaw((std::istreambuf_iterator<char>(manifestIn)), std::istreambuf_iterator<char>());
    auto manifest = decodeRecord(manifestRaw, 1024 * 1024);
    auto *manifestEntries = std::get_if<Value::Map>(&manifest.data);
    require(manifestEntries != nullptr, "Manifest must be a CBOR map");
    Value *segmentsVal = nullptr;
    for (auto &[k, v] : *manifestEntries) {
        if (const auto *name = std::get_if<std::string>(&k.data); name && *name == "segments") {
            segmentsVal = &v;
            break;
        }
    }
    auto *segments = segmentsVal ? std::get_if<Value::Array>(&segmentsVal->data) : nullptr;
    require(segments && segments->size() == 1, "Expected a single-segment checkpoint manifest");
    const std::string gen(textMember(segments->front(), "generation"));
    require(!gen.empty(), "Missing segment generation");

    std::filesystem::create_directories(dstNamespace);
    require(::chmod(dstNamespace.c_str(), 0700) == 0, "Cannot set namespace permissions");

    const auto srcSegment = srcNamespace / (gen + ".mlb");
    const auto dstSegment = dstNamespace / (gen + ".mlb");
    std::ifstream in(srcSegment, std::ios::binary);
    require(in.good(), "Cannot open source segment");
    std::ofstream out(dstSegment, std::ios::binary | std::ios::trunc);
    require(out.good(), "Cannot create destination segment");

    struct StripVisitor final : RecordVisitor {
        explicit StripVisitor(std::ostream &stream) : writer(stream, Carrier::Mlb) {}
        FrameWriter writer;
        Sha256 sha;
        Digest digest{};

        void record(Carrier, RecordKind kind, const Value &, ByteView raw) override
        {
            if (kind == Header) {
                auto envelope = decodeRecord(raw);
                auto &body = std::get<Value::Map>(envelope.data).front().second;
                auto &fields = std::get<Value::Map>(body.data);
                for (auto it = fields.begin(); it != fields.end(); ++it) {
                    if (const auto *name = std::get_if<std::string>(&it->first.data); name && *name == "extensions") {
                        auto &ext = std::get<Value::Map>(it->second.data);
                        std::erase_if(ext, [](const auto &entry) {
                            const auto *key = std::get_if<std::string>(&entry.first.data);
                            return key && *key == "org.muzaiten.recovery-listener.v1";
                        });
                        if (ext.empty()) fields.erase(it);
                        break;
                    }
                }
                const auto encoded = encodeRecord(envelope);
                sha.add(encoded);
                writer.writeRecord(encoded);
            } else if (kind == Trailer) {
                digest = sha.finish();
                auto envelope = decodeRecord(raw);
                auto &body = std::get<Value::Map>(envelope.data).front().second;
                setMember(body, "sha256", Value{Bytes(digest.begin(), digest.end())});
                writer.writeRecord(encodeRecord(envelope));
            } else {
                sha.add(raw);
                writer.writeRecord(raw);
            }
        }

        void finish(const Digest &) override { writer.finish(); }
    };

    StripVisitor visitor(out);
    StructureOptions options{};
    options.profile = ValueProfile::Muzaiten;
    (void)traverseDocument(in, options, &visitor);
    out.close();
    require(out.good(), "Failed writing stripped segment");
    require(::chmod(dstSegment.c_str(), 0600) == 0, "Cannot set segment permissions");

    setMember(segments->front(), "sha256", Value{Bytes(visitor.digest.begin(), visitor.digest.end())});
    const auto updatedManifest = encodeRecord(manifest);
    const auto dstManifest = dstNamespace / "current.cbor";
    std::ofstream manifestOut(dstManifest, std::ios::binary | std::ios::trunc);
    manifestOut.write(reinterpret_cast<const char *>(updatedManifest.data()),
        static_cast<std::streamsize>(updatedManifest.size()));
    manifestOut.close();
    require(manifestOut.good(), "Failed writing stripped manifest");
    require(::chmod(dstManifest.c_str(), 0600) == 0, "Cannot set manifest permissions");

    std::cout << toHex(visitor.digest) << '\n';
}

ActivationPhase activationPhase(std::string_view phaseName)
{
    if (phaseName == "before-reclaim-delete") return ActivationPhase::BeforeReclaimDelete;
    if (phaseName == "after-reclaim-quarantine") return ActivationPhase::AfterReclaimQuarantine;
    if (phaseName == "after-reclaim-owner-marked") return ActivationPhase::AfterReclaimOwnerMarked;
    if (phaseName == "before-verify-new-stage") return ActivationPhase::BeforeVerifyNewStage;
    if (phaseName == "before-staged-cut-record") return ActivationPhase::BeforeStagedCutRecord;
    if (phaseName == "before-receipt-publish") return ActivationPhase::BeforeReceiptPublish;
    if (phaseName == "after-receipt-publish") return ActivationPhase::AfterReceiptPublish;
    if (phaseName == "after-stage-promote") return ActivationPhase::AfterStagePromote;
    if (phaseName == "before-stage-cleanup") return ActivationPhase::BeforeStageCleanup;
    throw std::runtime_error("Unknown activation phase");
}

// Creates the profile's library and dies at the named step.
int createPhase(const char *root, std::string_view phase)
{
    ::setenv("MUZAITEN_STATE_ROOT", root, 1);
    const auto target = activationPhase(phase);
    const auto created = createNewInstallation(AppPaths::resolveProfile(), [&](ActivationPhase at) {
        if (at == target) ::kill(::getpid(), SIGKILL);
    });
    std::cout << take(created).text() << '\n';
    return 0;
}

int activatePhase(int argc, char **argv)
{
    require(argc == 14 || argc == 15,
        "Expected mode, phase, source, lineage, point, destination, prior, operation, reconciliation and optional listener");
    const std::string_view mode(argv[2]);
    require(mode == "pause" || mode == "interrupt" || mode == "cancel-pause-cleanup", "Unknown activation phase mode");
    const std::string_view phaseName(argv[3]);
    const auto targetPhase = activationPhase(phaseName);

    ListenerReconciliation reconciliation = ListenerReconciliation::None;
    const std::string_view recName(argv[13]);
    if (recName == "none") reconciliation = ListenerReconciliation::None;
    else if (recName == "link") reconciliation = ListenerReconciliation::Link;
    else if (recName == "keep-separate") reconciliation = ListenerReconciliation::KeepSeparate;
    else throw std::runtime_error("Unknown reconciliation mode");

    const auto digest = fromHex(argv[9]);
    ActivateCheckpointRestore request;
    request.source = argv[4];
    request.lineage = {argv[5], argv[6], argv[7]};
    request.point.generation = argv[8];
    require(digest.size() == request.point.digest.size(), "Expected a checkpoint digest");
    std::ranges::copy(digest, request.point.digest.begin());
    request.destination = argv[10];
    request.priorGeneration = argv[11];
    request.operation = argv[12];
    request.reconciliation = reconciliation;
    if (argc == 15) request.listener = argv[14];

    bool cancelled = false;
    const auto result = activateCheckpointRestore(request, {}, [&] { return cancelled; }, [&](ActivationPhase at) {
        if (mode == "cancel-pause-cleanup") {
            if (at == targetPhase) {
                cancelled = true;
                return;
            }
            if (at == ActivationPhase::BeforeStageCleanup && cancelled) {
                std::cout << "paused" << std::endl;
                require(std::cin.get() == '\n', "Activation cleanup pause was interrupted");
            }
            return;
        }
        if (at != targetPhase) return;
        if (mode == "interrupt") ::kill(::getpid(), SIGKILL);
        std::cout << "paused" << std::endl;
        require(std::cin.get() == '\n', "Activation pause was interrupted");
    });
    if (!result) {
        std::cerr << result.error().detail << '\n';
        if (result.error().code == CoreErrorCode::Cancelled) return 130;
        return result.error().code == CoreErrorCode::Busy ? 4 : 1;
    }
    const muzaiten::native::Json out = {
        {"operation", result->operation},
        {"prior_generation", result->priorGeneration},
        {"installed", {
            {"installation", result->installed.installation},
            {"core_origin", result->installed.coreOrigin},
            {"history_origin", result->installed.historyOrigin},
        }},
        {"replayed", result->replayed},
    };
    std::cout << out.dump() << '\n';
    return 0;
}

int freshRestorePhase(int argc, char **argv)
{
    require(argc == 12 || argc == 13,
        "Expected mode, phase, source, lineage, point, destination, operation and optional listener");
    const std::string_view mode(argv[2]);
    require(mode == "pause" || mode == "interrupt", "Unknown fresh restore phase mode");
    const std::string_view phaseName(argv[3]);
    FreshRestorePhase targetPhase{};
    if (phaseName == "before-publish") targetPhase = FreshRestorePhase::BeforePublish;
    else if (phaseName == "after-publish-before-owner-clear") targetPhase = FreshRestorePhase::AfterPublishBeforeOwnerClear;
    else if (phaseName == "after-reclaim-quarantine") targetPhase = FreshRestorePhase::AfterReclaimQuarantine;
    else if (phaseName == "after-reclaim-owner-marked") targetPhase = FreshRestorePhase::AfterReclaimOwnerMarked;
    else if (phaseName == "after-reclaim-first-unlink") targetPhase = FreshRestorePhase::AfterReclaimFirstUnlink;
    else throw std::runtime_error("Unknown fresh restore phase");

    const auto digest = fromHex(argv[9]);
    RestoreCheckpoint request;
    request.source = argv[4];
    request.lineage = {argv[5], argv[6], argv[7]};
    request.point.generation = argv[8];
    require(digest.size() == request.point.digest.size(), "Expected a checkpoint digest");
    std::ranges::copy(digest, request.point.digest.begin());
    request.destination = argv[10];
    request.operation = argv[11];
    if (argc == 13) request.listener = argv[12];

    const auto result = restoreCheckpoint(request, {}, {}, [&](FreshRestorePhase at) {
        if (at != targetPhase) return;
        if (mode == "interrupt") ::kill(::getpid(), SIGKILL);
        std::cout << "paused" << std::endl;
        require(std::cin.get() == '\n', "Fresh restore pause was interrupted");
    });
    if (!result) {
        std::cerr << result.error().detail << '\n';
        return result.error().code == CoreErrorCode::Busy ? 4 : 1;
    }
    const muzaiten::native::Json out = {
        {"operation", result->operation},
        {"installed", {
            {"installation", result->installed.installation},
            {"core_origin", result->installed.coreOrigin},
            {"history_origin", result->installed.historyOrigin},
        }},
        {"replayed", result->replayed},
    };
    std::cout << out.dump() << '\n';
    return 0;
}

void encodeDocument(const std::filesystem::path &outputPath, Carrier carrier)
{
    std::ofstream output(outputPath, std::ios::binary | std::ios::trunc);
    require(bool(output), "Cannot open document output file");
    DocumentWriter writer(output, carrier);
    for (std::string line; std::getline(std::cin, line);) {
        if (line.empty()) continue;
        const auto raw = buildTwinRecord(line + '\n');
        const auto record = decodeRecord(raw);
        const auto *named = get<Value::Map>(&record);
        require(named && named->size() == 1, "Expected one named document record");
        writer.add(recordKind(asText(named->front().first)), raw);
    }
    const auto digest = writer.finish();
    output.flush();
    require(bool(output), "Failed writing document output file");
    std::cout << toHex(digest) << '\n';
}

int run(int argc, char **argv)
{
    if (argc == 4 && std::string_view(argv[1]) == "strip-listener") {
        stripListener(argv[2], argv[3]);
        return 0;
    }
    if (argc == 4 && std::string_view(argv[1]) == "create-phase") return createPhase(argv[2], argv[3]);
    if (argc >= 14 && std::string_view(argv[1]) == "activate-phase") {
        return activatePhase(argc, argv);
    }
    if (argc >= 12 && std::string_view(argv[1]) == "fresh-restore-phase") {
        return freshRestorePhase(argc, argv);
    }
    require(argc >= 4, "Expected isolated root, generation and command");
    if (std::string_view(argv[3]) == "encode-mzt" || std::string_view(argv[3]) == "encode-mlb"
        || std::string_view(argv[3]) == "encode-mhm") {
        const auto format = std::string_view(argv[3]) == "encode-mlb" ? Carrier::Mlb
            : std::string_view(argv[3]) == "encode-mhm" ? Carrier::Mhm : Carrier::Mzt;
        encodeDocument(argv[1], format);
        return 0;
    }
    if (std::string_view(argv[3]) == "restore-control") {
        restoreControl(argc, argv);
        return 0;
    }
    ::setenv("MUZAITEN_STATE_ROOT", argv[1], 1);
    const auto path = take(HistoryPath::checked(AppPaths::resolveProfile(), take(GenerationId::parse(argv[2]))));
    const std::string_view command(argv[3]);
    muzaiten::test::ProcessCoordinator owner;
    take(await<void>([&](auto ready) {
        owner = muzaiten::test::makeProcessCoordinator(path,
            (command == "seed" || command == "init-only") ? DomainOpen::InitializePair : DomainOpen::ExistingPair, std::move(ready));
    }));
    if (command == "init-only") {
        return 0;
    } else if (command == "seed") {
        seed(*owner);
    } else if (command == "mutate") {
        require(argc == 5, "Expected retired playlist");
        mutate(*owner, argv[4]);
    } else if (command == "retire-playlist") {
        require(argc == 5, "Expected playlist identity");
        edit(*owner, "retire-playlist-" + std::string(argv[4]), PlaylistCommand{UpdatePlaylist{argv[4], {}, {}, true}});
    } else if (command == "reorder-playlist") {
        require(argc >= 6, "Expected command id, playlist identity, and ordered occurrences");
        std::vector<std::string> order;
        for (int i = 6; i < argc; ++i) order.emplace_back(argv[i]);
        edit(*owner, argv[4], PlaylistCommand{ReorderPlaylistOccurrences{argv[5], std::move(order)}});
    } else if (command == "retire-queue") {
        require(argc == 5, "Expected queue key");
        edit(*owner, "retire-queue-" + std::string(argv[4]), QueueCommand{RemoveQueueSnapshots{{argv[4]}}});
    } else if (command == "observe-listen") {
        require(argc == 6, "Expected an observation ID and listen body");
        AdmitCatalogue context;
        context.records.push_back(recording(recordingId));
        const auto accepted = submit<CrossStoreOutcome>(*owner, CrossStoreCommand{argv[4], {
            .catalogue = std::move(context), .requiredRecording = recordingId,
            .history = {{Listen, buildTwinRecord(std::string(argv[5]) + '\n')}}}});
        require(accepted.historyChanged && !accepted.quarantine, "Listen observation was not admitted");
    } else if (command == "append") {
        submit<NativeListenOutcome>(*owner, listen(30));
    } else if (command == "listen-place") {
        require(argc == 5, "Expected occurrence identity");
        auto play = listen(31);
        play.occurrence = argv[4];
        std::cout << submit<NativeListenOutcome>(*owner, std::move(play)).id << '\n';
    } else if (command == "remove-place") {
        require(argc == 6, "Expected playlist and occurrence identity");
        edit(*owner, "remove-held-place", PlaylistCommand{RemovePlaylistOccurrences{argv[4], {argv[5]}}});
    } else if (command == "retiring-place") {
        require(argc == 5, "Expected playlist identity");
        const auto store = take(CoreStore::open(path.corePath()));
        const auto places = take(store.playlistOccurrences(argv[4]));
        require(places.size() == 1, "Expected a playlist with exactly one place");
        std::cout << textMember(places.front().body, "id") << '\n';
    } else if (command == "restored") {
        const auto core = take(CoreStore::open(path.corePath()));
        const auto history = take(HistoryStore::open(path));
        const auto current = take(core.currentQueue());
        muzaiten::native::Json report = {
            {"listens", static_cast<std::int64_t>(take(history.listenCount()))},
            {"saved", static_cast<std::int64_t>(take(core.savedQueues()).size())},
            {"outside", bool(take(core.find(secondRecording)))},
            {"sources", static_cast<std::int64_t>(take(core.recordingSources(recordingId)).size())},
            {"pending", bool(take(history.nextNativeListenAssociation(take(history.installation()).frontier)))},
        };
        if (current) {
            muzaiten::native::Json places = muzaiten::native::Json::array();
            const auto page = take(core.currentQueuePage(0, 16));
            require(page.has_value(), "Restored current queue did not reopen");
            for (const auto &place : *page)
                places.push_back(std::string(textMember(place.body, "id")));
            report["current"] = {
                {"index", static_cast<std::int64_t>(current->metadata.currentIndex)},
                {"next", static_cast<std::int64_t>(current->metadata.playNextIndex)},
                {"places", std::move(places)},
            };
        }
        if (argc == 5) {
            if (std::string_view(argv[4]).starts_with("occurrence_")) {
                report["held_place"] = take(core.holdsOccurrence(argv[4]));
            } else {
                const auto place = take(history.listenOccurrence(argv[4]));
                report["occurrence"] = place ? muzaiten::native::Json(*place) : muzaiten::native::Json(nullptr);
            }
        }
        std::cout << report.dump() << '\n';
    } else if (command == "edit-restored-rating") {
        const auto state = take(take(CoreStore::open(path.corePath())).installation());
        edit(*owner, TypeId::mint("edit").format(), EditAnnotation{state.listener, recordingId, 100'000, RatingEdit{87}});
    } else if (command == "revoke") {
        edit(*owner, "revoke-trust", SetOriginTrust{actor, UserTrust::Revoke});
    } else if (command == "scale") {
        require(argc == 5, "Expected scale count");
        seedHistory(*owner, take(take(HistoryStore::open(path)).installation()), std::stoull(argv[4]));
    } else if (command == "bench") {
        require(argc == 6, "Expected bench folder and run count");
        bench(*owner, argv[4], static_cast<unsigned>(std::stoul(argv[5])));
    } else if (command == "rollover") {
        require(argc == 5, "Expected output folder");
        const auto outcome = take(await<CheckpointOutcome>([&](auto done) {
            take(checkpoint(*owner, owner->aliveToken(), argv[4], CheckpointMode::Rollover, std::move(done)));
        }));
        std::cout << (outcome.published ? "published" : "reused") << ' ' << outcome.manifest.segments.size() << '\n';
    } else if (command == "export-file") {
        require(argc == 5, "Expected export file");
        take(await<CheckpointFileExportOutcome>([&](auto done) {
            take(exportCheckpointFile(*owner, owner->aliveToken(), argv[4], std::move(done)));
        }));
    } else if (command == "interrupt" || command == "pause") {
        require(argc == 6, "Expected interruption folder and phase");
        const auto phase = static_cast<CheckpointPhase>(std::stoi(argv[5]));
        take(await<CheckpointOutcome>([&](auto done) {
            take(checkpoint(*owner, owner->aliveToken(), argv[4], CheckpointMode::Advance, std::move(done), {},
                [phase, command](CheckpointPhase at) {
                    if (at != phase) return;
                    if (command == "interrupt") ::kill(::getpid(), SIGKILL);
                    std::cout << "paused" << std::endl;
                    require(std::cin.get() == '\n', "Checkpoint pause was interrupted");
                }));
        }));
        require(command == "pause", "Checkpoint did not stop at the requested boundary");
    } else {
        require(argc == 5, "Expected output folder");
        const auto saved = concurrent(*owner, argv[4], command);
        if (saved.published) {
            std::cout << saved.manifest.segments.back().generation << ' ' << saved.manifest.cut.coreFrontier
                << ' ' << saved.manifest.cut.historyFrontier << '\n';
        }
    }
    return 0;
}

}

int main(int argc, char **argv)
{
    muzaiten::native::EventLoop loop;
    muzaiten::native::EventLoopScope loopScope(&loop);
    try {
        return run(argc, argv);
    } catch (const CoreError &error) {
        std::cerr << error.detail << '\n';
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
    }
    return 1;
}
