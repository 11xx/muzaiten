#include "ProcessCoordinator.h"

#include "domain/CoreSql.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TypeId.h"

#include <QCoreApplication>
#include <QEventLoop>
#include <QTemporaryDir>
#include <QTimer>
#include <iostream>

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;

namespace {

void require(bool condition, const char *message)
{
    if (!condition) throw std::runtime_error(message);
}

template<class T>
T take(CoreResult<T> result)
{
    if (!result) throw result.error();
    if constexpr (!std::is_void_v<T>) return std::move(*result);
}

template<class T, class Start>
CoreResult<T> await(Start start)
{
    std::optional<CoreResult<T>> result;
    QEventLoop loop;
    start([&](CoreResult<T> value) { result.emplace(std::move(value)); loop.quit(); });
    if (!result) {
        QTimer::singleShot(8000, &loop, &QEventLoop::quit);
        loop.exec();
    }
    require(result.has_value(), "Core playlist callback timed out");
    return std::move(*result);
}

CoreResult<CoreCommandOutcome> submit(DomainCoordinator &owner, CoreCommand command)
{
    return await<CoreCommandOutcome>([&](auto done) { take(owner.submit(&owner, std::move(command), done)); });
}

PlaylistOccurrenceInput occurrence(std::string_view title, std::string_view status, std::optional<std::string> recording)
{
    auto body = object();
    auto display = object();
    setMember(display, "title", stringValue(title));
    setMember(display, "artist", stringValue("Fixture Artist"));
    setMember(display, "album", stringValue("Fixture Album"));
    setMember(display, "duration_ms", Value{std::uint64_t{800}});
    setMember(body, "display", std::move(display));
    setMember(body, "status", stringValue(status));
    setMember(body, "recording", recording ? stringValue(*recording) : Value{});
    return {encodeRecord(body)};
}

void validateDocument(const CorePath &path, const CoreStore &reader, const std::string &id,
    const std::string &recording, const std::filesystem::path &file)
{
    const TransformOptions options;
    TransformContext context(options);
    TransformRecords records(&context.memory);
    const auto append = [&](RecordKind kind, Value body) {
        records.emplace_back(kind, encodeNamed(kind, body), &context.memory);
    };
    auto reference = object();
    setMember(reference, "id", stringValue(recording));
    append(RecordKind::Recording, std::move(reference));
    for (auto &row : take(reader.playlistOccurrences(id))) append(RecordKind::Occurrence, std::move(row.body));

    const auto coreFile = std::filesystem::path(path.profilePaths().data.toStdString())
        / "generations" / path.generationId().text() / "core.sqlite";
    detail::Database sql(coreFile, false, true);
    detail::Query former(sql, R"(SELECT o.body FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid
        WHERE o.current=0 ORDER BY i.public_id)");
    unsigned count = 0;
    while (former.next()) {
        append(RecordKind::Former, decodeRecord(former.bytes(0)));
        ++count;
    }
    require(count == 1, "Removed occurrence must remain as a former record");
    for (auto &[kind, body] : take(reader.playlistHistory(id))) append(kind, std::move(body));
    auto playlist = take(reader.playlist(id));
    writeCheckedDocument(Carrier::Mzt, playlist->header, records, file, context, true);
    require(readDocumentFile(file).carrier == Carrier::Mzt, "Native reader refused stored playlist history");
}

void exercise()
{
    QTemporaryDir scratch;
    require(scratch.isValid(), "Private playlist test root missing");
    qputenv("MUZAITEN_STATE_ROOT", scratch.path().toUtf8());
    const auto generation = GenerationId::mint();
    const auto pair = take(HistoryPath::checked(AppPaths::resolveProfile(), generation));
    const auto &path = pair.corePath();
    muzaiten::test::ProcessCoordinator owner;
    take(await<void>([&](auto ready) {
        owner = muzaiten::test::makeProcessCoordinator(pair, DomainOpen::InitializePair, ready);
    }));

    unsigned changes = 0;
    owner->observePlaylistChanges(owner.get(), [&] { ++changes; });
    const auto install = take(take(CoreStore::open(path)).installation());
    const auto catalogue = take(take(CoreStore::open(path)).localCatalogueRevision());
    const auto recording = TypeId::mint("recording").format();
    const auto create = take(submit(*owner, {"create", PlaylistCommand{CreatePlaylist{
        "Fixture", "Description", "example.order", "unlisted", true, true}}, install.frontier}));
    require(create.playlistId.has_value(), "Create must return a portable playlist ID");
    const auto id = *create.playlistId;
    const CoreCommand append{"append", PlaylistCommand{AppendPlaylistOccurrences{id, {
        occurrence("Chorus", "resolved", recording), occurrence("Interlude", "unresolved", {}),
        occurrence("Chorus", "resolved", recording), occurrence("Absent", "missing", {})}}}, create.acceptedFrontier};
    const auto inserted = take(submit(*owner, append));
    require(inserted.occurrenceIds.size() == 4 && inserted.occurrenceIds[0] != inserted.occurrenceIds[2],
        "Duplicate recordings must have distinct occurrence IDs");
    const auto replay = take(submit(*owner, append));
    require(replay.replayed && !replay.playlistChanged && replay.occurrenceIds == inserted.occurrenceIds && changes == 2,
        "Replay must return the original IDs without a write notification");
    const auto ids = inserted.occurrenceIds;

    const auto rejected = [&](std::string token, PlaylistCommand act, std::optional<std::uint64_t> frontier,
        std::string_view rule) {
        const auto result = submit(*owner, {std::move(token), std::move(act), frontier});
        require(!result && result.error().detail.contains(rule), "Playlist command was not rejected for the expected rule");
    };
    rejected("stale", {UpdatePlaylist{id, "Stale", {}}}, install.frontier, "frontier");
    rejected("invalid-order", {ReorderPlaylistOccurrences{id, {ids[0], ids[0], ids[2], ids[3]}}}, {}, "order");
    rejected("invalid-resolved", {AppendPlaylistOccurrences{id, {occurrence("Bad", "resolved", {})}}}, {},
        "OCC-RESOLVED-NO-RECORDING");
    rejected("invalid-missing", {AppendPlaylistOccurrences{id, {occurrence("Bad", "missing", recording)}}}, {},
        "OCC-UNRESOLVED-RECORDING");
    rejected("invalid-unresolved", {AppendPlaylistOccurrences{id, {occurrence("Bad", "unresolved", recording)}}}, {},
        "OCC-UNRESOLVED-RECORDING");
    require(changes == 2, "Refused commands must not notify playlist changes");

    const auto run = [&](const char *key, PlaylistCommand act) {
        return take(submit(*owner, {key, std::move(act), {}}));
    };
    run("rename", {UpdatePlaylist{id, "Renamed", "Revised description"}});
    run("retarget", {UpdatePlaylistOccurrence{id, ids[1], occurrence("Edited", "missing", {})}});
    run("reverse", {ReorderPlaylistOccurrences{id, {ids[2], ids[1], ids[0], ids[3]}}});
    run("remove", {RemovePlaylistOccurrences{id, {ids[1], ids[3]}}});
    run("restore", {RestorePlaylistOccurrences{id, ids}});
    run("later", {AppendPlaylistOccurrences{id, {occurrence("Later", "missing", {})}}});
    run("undo-later", {RestorePlaylistOccurrences{id, ids}});
    owner.reset();

    {
        auto reader = take(CoreStore::open(path));
        const auto list = take(reader.playlists());
        require(list.size() == 1 && list.front().itemCount == 4, "Reopened playlist count differs");
        const auto &header = list.front().header;
        require(textMember(header, "name") == "Renamed" && textMember(header, "description") == "Revised description"
            && textMember(header, "ordering") == "example.order" && textMember(header, "visibility") == "unlisted"
            && *get<bool>(member(header, "collaborative")) && *get<bool>(member(header, "voting"))
            && member(header, "updated_at"), "Playlist header lost saved fields");
        const auto current = take(reader.playlistOccurrences(id));
        for (std::size_t i = 0; i < ids.size(); ++i)
            require(current[i].place == static_cast<std::int64_t>(i) && textMember(current[i].body, "id") == ids[i],
                "Undo must revive original occurrence IDs at their prior ordinals");
        require(textMember(*member(current[1].body, "display"), "title") == "Edited" &&
            std::holds_alternative<std::monostate>(member(current[1].body, "recording")->data),
            "Missing occurrence must keep its edited display and null recording");
        require(take(reader.localCatalogueRevision()) == catalogue, "Playlist-only changes advanced the catalogue revision");
        validateDocument(path, reader, id, recording, std::filesystem::path(scratch.path().toStdString()) / "test.mzt");
    }

    take(await<void>([&](auto ready) {
        owner = muzaiten::test::makeProcessCoordinator(pair, DomainOpen::ExistingPair, ready);
    }));
    run("retire", {UpdatePlaylist{id, {}, {}, true}});
    const auto retired = take(CoreStore::open(path));
    require(take(retired.playlists()).empty() && !take(retired.playlist(id)), "Retired playlist remained visible");
    require(!take(retired.playlistHistory(id)).empty(), "Retirement lost playlist history");
}

void exerciseQueues()
{
    // Queue commands own their history and frontier without invalidating
    // catalogue readers. Ring eviction, cursor writes and lookup are public.
    QTemporaryDir scratch;
    require(scratch.isValid(), "Private queue test root missing");
    qputenv("MUZAITEN_STATE_ROOT", scratch.path().toUtf8());
    const auto pair = take(HistoryPath::checked(AppPaths::resolveProfile(), GenerationId::mint()));
    const auto &path = pair.corePath();
    auto owner = muzaiten::test::ProcessCoordinator{};
    take(await<void>([&](auto ready) { owner = muzaiten::test::makeProcessCoordinator(pair, DomainOpen::InitializePair, ready); }));
    unsigned changes = 0;
    owner->observeQueueChanges(owner.get(), [&](bool) { ++changes; });
    const auto catalogue = take(take(CoreStore::open(path)).localCatalogueRevision());
    const auto frontier = take(take(CoreStore::open(path)).installation()).frontier;
    const auto recording = TypeId::mint("recording").format();
    const auto repeat = TypeId::mint("occurrence").format();
    const std::vector<QueueOccurrenceInput> inputs{{repeat, occurrence("First", "resolved", recording)},
        {repeat, occurrence("First", "resolved", recording)}, {{}, occurrence("Held", "missing", {})},
        {{}, occurrence("Pending", "unresolved", {})}};
    QueueMetadata cursor{.key = "queue:current", .currentIndex = 1, .playNextIndex = 3};
    const CoreCommand replace{"current", QueueCommand{ReplaceCurrentQueue{cursor, inputs}}, frontier};
    const auto current = take(submit(*owner, replace));
    require(current.occurrenceIds.size() == 4 && current.occurrenceIds[0] == repeat
        && current.occurrenceIds[1] != repeat, "Repeated tracks must have distinct occurrences");
    require(take(submit(*owner, replace)).replayed && changes == 1, "Queue replay notified twice");
    const auto stale = submit(*owner, {"stale", QueueCommand{UpdateQueueCursor{"queue:current", 0, 1}}, frontier});
    require(!stale && stale.error().code == CoreErrorCode::StaleRevision, "Queue command ignored its frontier");
    take(submit(*owner, {"cursor", QueueCommand{UpdateQueueCursor{"queue:current", 2, 4}}, current.acceptedFrontier}));

    QueueMetadata snapshot{.key = "queue:named-one", .name = "Named", .currentIndex = 1, .playNextIndex = 2};
    const auto saved = take(submit(*owner, {"named-one", QueueCommand{SaveNamedQueue{snapshot, inputs}}, {}}));
    snapshot.key = "queue:named-two";
    const auto named = take(submit(*owner, {"named-two", QueueCommand{SaveNamedQueue{snapshot, inputs}}, {}}));
    require(named.playlistId != saved.playlistId && named.playlistId != current.playlistId
        && named.occurrenceIds.front() != repeat, "Saved copies must own their document and occurrences");
    for (const auto &key : {"auto-first", "auto-last", "radio-first", "radio-last"}) {
        snapshot.key = key;
        take(submit(*owner, {key, QueueCommand{PushQueueBacklog{snapshot, inputs,
            std::string_view(key).starts_with("radio"), 1}}, {}}));
    }

    for (auto scheme : {"http", "https"}) {
        auto bad = decodeRecord(inputs.front().value.body);
        auto extensions = object();
        setMember(extensions, "org.muzaiten", stringValue(std::string(scheme) + "://example.invalid/leased"));
        setMember(bad, "extensions", std::move(extensions));
        const auto rejected = submit(*owner, {scheme, QueueCommand{ReplaceCurrentQueue{
            QueueMetadata{.key = "queue:rejected"}, {{{}, {encodeRecord(bad)}}}}}, {}});
        require(!rejected && rejected.error().code == CoreErrorCode::Rejected
            && rejected.error().detail == "Stream URLs cannot be saved in queues", "Queue persisted a stream URL");
    }

    {
        const auto reader = take(CoreStore::open(path));
        const auto live = take(reader.currentQueue());
        require(live && live->id == current.playlistId && live->metadata.currentIndex == 2
            && live->metadata.playNextIndex == 4 && live->occurrences.size() == 4, "Current queue did not survive ring eviction");
        require(textMember(live->occurrences[0].body, "id") == repeat
            && take(reader.playlistHistory(live->id)).size() == 1, "Cursor update rewrote queue history");
        require(textMember(live->occurrences[2].body, "status") == "missing"
            && textMember(*member(live->occurrences[2].body, "display"), "title") == "Held"
            && textMember(live->occurrences[3].body, "status") == "unresolved", "Missing and unresolved snapshots changed");
        require(take(reader.playlists()).empty() && !take(reader.playlist(live->id)), "Queue leaked into playlists");
        require(take(reader.savedQueues()).size() == 3 && !take(reader.queueDocument("auto-first"))
            && !take(reader.queueDocument("radio-first")) && !take(reader.queueDocument("queue:named-one")),
            "Queue ring or named replacement retained a superseded document");
        require(take(reader.queueDocument("queue:named-two"))->id == named.playlistId,
            "Saved queue lookup did not use its key");
        require(take(reader.localCatalogueRevision()) == catalogue, "Queue commands advanced the catalogue revision");
    }
    take(submit(*owner, {"trim", QueueCommand{TrimQueueBacklogs{0, -1}}, {}}));
    take(submit(*owner, {"remove", QueueCommand{RemoveQueueSnapshots{{*named.playlistId, *current.playlistId}}}, {}}));
    cursor.currentIndex = 0;
    cursor.playNextIndex = 1;
    const auto updated = take(submit(*owner, {"replace", QueueCommand{ReplaceCurrentQueue{cursor, {inputs.front()}}}, {}}));
    require(updated.occurrenceIds == std::vector<std::string>{repeat}, "Replacement changed a surviving occurrence ID");
    const auto reader = take(CoreStore::open(path));
    require(take(reader.currentQueue())->id == current.playlistId && take(reader.savedQueues()).size() == 1,
        "Trim or removal touched the wrong queue");
    const auto coreFile = std::filesystem::path(path.profilePaths().data.toStdString()) / "generations"
        / path.generationId().text() / "core.sqlite";
    detail::Database sql(coreFile, false, true);
    detail::Query former(sql, R"(SELECT count(*) FROM occurrence o JOIN identity i ON i.rid=o.playlist_rid
        WHERE o.current=0 AND i.public_id=?1)", *current.playlistId);
    require(former.next() && former.integer(0) == 3, "Removed current occurrences did not become former rows");
}

void seedPlaylist(const char *root, const char *generation)
{
    qputenv("MUZAITEN_STATE_ROOT", root);
    const auto id = take(GenerationId::parse(generation));
    const auto pair = take(HistoryPath::checked(AppPaths::resolveProfile(), id));
    muzaiten::test::ProcessCoordinator owner;
    take(await<void>([&](auto ready) { owner = muzaiten::test::makeProcessCoordinator(pair, DomainOpen::ExistingPair, ready); }));
    take(submit(*owner, {"schema14-fixture", PlaylistCommand{CreatePlaylist{
        .name = "Schema 14 fixture", .description = "Held during upgrade",
        .occurrences = {occurrence("Missing at migration", "missing", {})}}}, {}}));
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication application(argc, argv);
    try {
        if (argc == 4 && std::string_view(argv[1]) == "--seed-playlist") seedPlaylist(argv[2], argv[3]);
        else if (argc == 2 && std::string_view(argv[1]) == "--queues") exerciseQueues();
        else exercise();
    } catch (const CoreError &error) {
        std::cerr << error.detail << '\n';
        return 1;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
