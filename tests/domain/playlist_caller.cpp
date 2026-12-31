#include "ProcessCoordinator.h"

#include "domain/CoreSql.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TypeId.h"
#include "native/EventLoop.h"
#include "native_test/NativeTestSupport.h"

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <set>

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
    start([&](CoreResult<T> value) { result.emplace(std::move(value)); });
    require(nt::waitFor([&] { return result.has_value(); }, 8000), "Core playlist callback timed out");
    return std::move(*result);
}

CoreResult<CoreCommandOutcome> submit(DomainCoordinator &owner, CoreCommand command)
{
    return await<CoreCommandOutcome>([&](auto done) { take(owner.submit(owner.aliveToken(), std::move(command), done)); });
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

    const auto coreFile = std::filesystem::path(path.profilePaths().data)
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

// A save of a whole edit happens completely or not at all.
void exerciseSaves()
{
    nt::TempDir scratch;
    require(scratch.isValid(), "Private playlist test root missing");
    nt::ScopedEnv stateEnv("MUZAITEN_STATE_ROOT", scratch.pathString());
    const auto pair = take(HistoryPath::checked(AppPaths::resolveProfile(), GenerationId::mint()));
    const auto &path = pair.corePath();
    muzaiten::test::ProcessCoordinator owner;
    take(await<void>([&](auto ready) {
        owner = muzaiten::test::makeProcessCoordinator(pair, DomainOpen::InitializePair, ready);
    }));
    unsigned changes = 0;
    owner->observePlaylistChanges(owner->aliveToken(), [&] { ++changes; });
    const auto created = take(submit(*owner, {"create", PlaylistCommand{CreatePlaylist{.name = "Fixture",
        .description = {}, .occurrences = {occurrence("Chorus", "missing", {}), occurrence("Interlude", "missing", {}),
            occurrence("Bridge", "missing", {}), occurrence("Absent", "missing", {})}}}, {}}));
    const auto id = *created.playlistId;
    const auto ids = created.occurrenceIds;
    const auto state = [&] {
        auto reader = take(CoreStore::open(path));
        auto playlist = take(reader.playlist(id));
        std::string text(textMember(playlist->header, "revision"));
        for (const auto &row : take(reader.playlistOccurrences(id))) {
            text += '\n' + std::string(textMember(row.body, "id"))
                + ' ' + std::string(textMember(*member(row.body, "display"), "title"));
        }
        return text;
    };
    const auto revision = [&] {
        return std::string(textMember(take(take(CoreStore::open(path)).playlist(id))->header, "revision"));
    };
    const auto before = state();
    const auto seen = revision();
    const auto added = [] { return std::vector{occurrence("Joined", "missing", {})}; };
    const auto refusedSave = [&](std::string token, SavePlaylistOccurrences edit, CoreErrorCode code) {
        const auto result = submit(*owner, {std::move(token), PlaylistCommand{std::move(edit)}, {}});
        require(!result && result.error().code == code, "A save was not refused for the expected reason");
        require(state() == before && changes == 1, "A refused save changed the playlist");
    };
    refusedSave("save-other-revision", {id, TypeId::mint("revision").format(), {"", ids[1]}, added()},
        CoreErrorCode::StaleRevision);
    refusedSave("save-unknown-row", {id, seen, {"", ids[1], TypeId::mint("occurrence").format()}, added()},
        CoreErrorCode::Rejected);
    refusedSave("save-row-twice", {id, seen, {"", ids[1], ids[1]}, added()}, CoreErrorCode::Rejected);
    refusedSave("save-new-row-left-over", {id, seen, {ids[1]}, added()}, CoreErrorCode::Rejected);
    refusedSave("save-bad-update", {id, seen, {ids[1], ""}, added(),
        {{id, ids[1], occurrence("Good", "missing", {})}, {id, ids[2], occurrence("Bad", "resolved", {})}}},
        CoreErrorCode::Rejected);

    const auto saved = take(submit(*owner, {"save", PlaylistCommand{SavePlaylistOccurrences{id, seen,
        {ids[3], "", ids[0]}, added(), {{id, ids[0], occurrence("Refrain", "missing", {})}}}}, {}}));
    require(saved.occurrenceIds.size() == 1 && changes == 2, "A save is one change");
    require(state() == revision() + '\n' + ids[3] + " Absent\n" + saved.occurrenceIds.front() + " Joined\n"
        + ids[0] + " Refrain", "A save must add, remove, move and change rows together");
    const auto after = state();
    const auto again = submit(*owner, {"save-again", PlaylistCommand{SavePlaylistOccurrences{id, seen, ids}}, {}});
    require(!again && again.error().code == CoreErrorCode::StaleRevision && state() == after,
        "A save from an outdated view must be refused");
}

void exercise()
{
    nt::TempDir scratch;
    require(scratch.isValid(), "Private playlist test root missing");
    nt::ScopedEnv stateEnv("MUZAITEN_STATE_ROOT", scratch.pathString());
    const auto generation = GenerationId::mint();
    const auto pair = take(HistoryPath::checked(AppPaths::resolveProfile(), generation));
    const auto &path = pair.corePath();
    muzaiten::test::ProcessCoordinator owner;
    take(await<void>([&](auto ready) {
        owner = muzaiten::test::makeProcessCoordinator(pair, DomainOpen::InitializePair, ready);
    }));

    unsigned changes = 0;
    owner->observePlaylistChanges(owner->aliveToken(), [&] { ++changes; });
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
        validateDocument(path, reader, id, recording, scratch.filePath("test.mzt"));
    }

    take(await<void>([&](auto ready) {
        owner = muzaiten::test::makeProcessCoordinator(pair, DomainOpen::ExistingPair, ready);
    }));
    run("retire", {UpdatePlaylist{id, {}, {}, true}});
    const auto retired = take(CoreStore::open(path));
    require(take(retired.playlists()).empty() && !take(retired.playlist(id)), "Retired playlist remained visible");
    require(!take(retired.playlistHistory(id)).empty(), "Retirement lost playlist history");
}

void exerciseArtworkExport()
{
    using Source = AdmitArtworkObservation::SourceKind;
    nt::TempDir scratch;
    require(scratch.isValid(), "Private artwork test root missing");
    nt::ScopedEnv stateEnv("MUZAITEN_STATE_ROOT", scratch.pathString());
    const auto pair = take(HistoryPath::checked(AppPaths::resolveProfile(), GenerationId::mint()));
    muzaiten::test::ProcessCoordinator owner;
    take(await<void>([&](auto ready) {
        owner = muzaiten::test::makeProcessCoordinator(pair, DomainOpen::InitializePair, ready);
    }));
    const auto recording = TypeId::mint("recording").format();
    const auto file = TypeId::mint("file").format();
    const auto listing = TypeId::mint("listing").format();
    const auto account = TypeId::mint("listing").format();
    AdmitCatalogue seed;
    seed.origin = take(take(CoreStore::open(pair.corePath())).installation()).writerOrigin;
    auto held = object();
    setMember(held, "id", stringValue(recording));
    seed.records.push_back({RecordKind::Recording, encodeRecord(held)});
    auto local = object();
    setMember(local, "id", stringValue(file));
    setMember(local, "locator", stringValue("/private/song.flac"));
    seed.records.push_back({RecordKind::File, encodeRecord(local)});
    for (const auto &id : {listing, account}) {
        auto item = object();
        setMember(item, "id", stringValue(id));
        setMember(item, "scope", stringValue(id == listing ? "public" : "account"));
        setMember(item, "service", stringValue("example"));
        setMember(item, "key", stringValue(id == listing ? "public-item" : "account-item"));
        seed.records.push_back({RecordKind::Listing, encodeRecord(item)});
    }
    take(submit(*owner, {"catalogue", std::move(seed), {}}));
    const auto created = take(submit(*owner, {"playlist", PlaylistCommand{CreatePlaylist{
        .name = "Artwork", .description = {}, .occurrences = {
            occurrence("Repeated", "resolved", recording), occurrence("Repeated", "resolved", recording)}}}, {}}));
    require(created.playlistId && created.occurrenceIds.size() == 2, "Missing artwork playlist");

    AdmitArtworkObservation image;
    image.recording = recording;
    image.sourceKind = Source::Catalogue;
    image.service = "example";
    image.artworkKey = "cover";
    image.listing = listing;
    image.sha256.fill(0xa1);
    image.width = image.height = 160;
    image.pdq.fill(0x55);
    image.placeholder = Bytes(25, 0);
    image.placeholder[3] = 7;
    image.placeholder.back() = 255;
    image.palette = {1, 0, 0, 0, 0, 0, 0, 4, 0};

    auto embedded = image;
    embedded.sourceKind = Source::Embedded;
    embedded.embeddedFile = file;
    embedded.embeddedPicture = 0;
    auto secondPicture = embedded;
    secondPicture.embeddedPicture = 1;
    auto sidecar = image;
    sidecar.sourceKind = Source::Sidecar;
    sidecar.sidecarLocator = "/private/cover.png";
    auto privateImage = image;
    privateImage.sourceKind = Source::Account;
    auto accountListing = image;
    accountListing.listing = account;
    auto anotherKey = image;
    anotherKey.artworkKey = "second-cover";
    auto unsignedImage = image;
    unsignedImage.hasPdq = false;
    unsignedImage.placeholder.clear();
    unsignedImage.palette.clear();

    // Equal bytes can be observed under different classes and independent locators.
    const AdmitArtworkObservations batch{{embedded, secondPicture, sidecar, privateImage, accountListing,
        unsignedImage, image, anotherKey, embedded}};
    const auto initial = take(submit(*owner, {"images", batch, {}}));
    const auto &ids = initial.evidenceIds;
    require(ids.size() == 9 && ids.front() == ids.back()
        && std::set<std::string>(ids.begin(), ids.end()).size() == 8,
        "Digest deduplication lost an observation or duplicated its source");
    const auto replay = take(submit(*owner, {"images", batch, {}}));
    require(replay.replayed && replay.evidenceIds == ids, "Image batch receipt changed");
    const auto again = take(submit(*owner, {"repeat", AdmitArtworkObservations{
        {anotherKey, privateImage, image, embedded, sidecar, accountListing}}, {}}));
    require(!again.changed && again.evidenceIds == std::vector{ids[7], ids[3], ids[6], ids[0], ids[2], ids[4]},
        "Stored observations were reused across sources");
    auto publicFirst = image;
    publicFirst.sha256.fill(0xb2);
    auto privateSecond = publicFirst;
    privateSecond.sourceKind = Source::Account;
    privateSecond.artworkKey = "private-key";
    privateSecond.palette[1] = 33;
    const auto first = take(submit(*owner, {"public", publicFirst, {}}));
    const auto second = take(submit(*owner, {"private", privateSecond, {}}));
    require(first.evidenceId && second.evidenceId && first.evidenceId != second.evidenceId,
        "A private observation reused stored public evidence");

    for (const auto source : {Source::Url, Source::Sidecar, Source::Account, Source::Catalogue}) {
        auto rejected = image;
        rejected.sourceKind = source;
        constexpr auto url = "https://example.invalid/p?token=secret";
        if (source == Source::Url) rejected.url = url;
        else if (source == Source::Sidecar) rejected.sidecarLocator = url;
        else rejected.artworkKey = url;
        const auto refused = submit(*owner, {TypeId::mint("cmd").format(), rejected, {}});
        require(!refused && refused.error().code == CoreErrorCode::Rejected, "Artwork delivery URL accepted");
    }

    const auto inspect = [&](const char *name, bool sharing, bool personal, bool unclassified = false) {
        const auto path = scratch.filePath(name);
        take(await<PairedCut>([&](auto done) {
            take(owner->submit(owner->aliveToken(), ExportPortable{Carrier::Mzt, path, *created.playlistId,
                {}, sharing, {}, personal, unclassified}, done));
        }));
        TransformContext context(TransformOptions{});
        CapturedDocument document(context);
        require(TransformInput(context).read(path, {}, &document).carrier == Carrier::Mzt,
            "Native reader rejected artwork export");
        std::vector<std::string> places;
        std::set<std::string> images;
        unsigned artworks = 0, direct = 0, files = 0, accountListings = 0;
        for (const auto &row : document.shared) {
            const auto [kind, body] = decodeNamed(row.bytes, context);
            const auto id = textMember(body, "id");
            if (kind == RecordKind::Occurrence) places.emplace_back(id);
            if (kind == RecordKind::Artwork) ++artworks;
            if (kind == RecordKind::File) ++files;
            if (kind == RecordKind::Listing && id == account) ++accountListings;
            if (kind == RecordKind::Link && textMember(body, "relation") == "depicted-by") ++direct;
            if (kind != RecordKind::Evidence || !oneOf(textMember(body, "kind"), "private-image/1|catalogue-image/1"))
                continue;
            images.emplace(id);
            const bool catalogue = id == ids[5] || id == ids[6] || id == ids[7] || id == *first.evidenceId;
            require(textMember(body, "kind") == (catalogue ? "catalogue-image/1" : "private-image/1")
                && (!sharing || catalogue), "Wrong artwork evidence class in export");
            const auto ref = text(member(member(body, "attribution"), "ref"));
            if (catalogue || id == ids[3] || id == *second.evidenceId)
                require(ref == listing, "Missing listing attribution");
            if (id == ids[4]) require(ref == account, "Account listing lost its private attribution");
            const auto *value = member(body, "value");
            const auto *digest = get<Bytes>(member(value, "sha256"));
            const bool other = id == *first.evidenceId || id == *second.evidenceId;
            require(digest && std::ranges::equal(*digest, other ? publicFirst.sha256 : image.sha256),
                "Observation changed digest");
            const auto *source = member(value, "source");
            if (id == ids[0] || id == ids[1]) {
                const auto *picture = get<std::uint64_t>(member(member(source, "embedded"), "picture"));
                require(picture && *picture == (id == ids[0] ? 0u : 1u)
                    && text(member(member(source, "embedded"), "file")) == file, "Embedded picture changed");
            }
            if (id == ids[2]) require(text(member(member(source, "sidecar"), "locator")) == sidecar.sidecarLocator,
                "Sidecar locator changed");
            if (catalogue) require(!source && text(member(value, "key")) ==
                (id == ids[7] ? anotherKey.artworkKey : image.artworkKey), "Catalogue source changed");
            const auto *sigs = member(value, "signatures");
            if (id == ids[5]) {
                require(!sigs, "Unsigned observation acquired another observation's measurements");
                continue;
            }
            const auto *pdq = get<Bytes>(member(sigs, "pdq/2"));
            const auto *placeholder = get<Bytes>(member(sigs, "placeholder/1"));
            const auto *palette = get<Bytes>(member(sigs, "palette/1"));
            require(pdq && std::ranges::equal(*pdq, image.pdq) && placeholder && *placeholder == image.placeholder
                && palette && *palette == (id == *second.evidenceId ? privateSecond.palette : image.palette),
                "Compact artwork measurements changed");
        }
        require(places == created.occurrenceIds, "Export collapsed duplicate occurrences");
        require(files == unsigned(!sharing) && accountListings == unsigned(!sharing), "Private source escaped projection");
        // Origins on links and observations require explicit personal admission.
        const bool carried = !sharing || personal;
        require(artworks == (carried ? 2u : 0u) && direct == artworks, "Unexpected depicted artwork count");
        std::set<std::string> expected;
        if (carried) expected = {ids[5], ids[6], ids[7], *first.evidenceId};
        if (!sharing) {
            expected.insert(ids.begin(), ids.end());
            expected.insert(*second.evidenceId);
        }
        require(images == expected, "Projected observation identities changed");
        return path;
    };
    const auto archive = inspect("archive.mzt", false, false);
    inspect("public.mzt", true, false);
    const auto share = inspect("sharing.mzt", true, true);
    inspect("all-optional.mzt", true, true, true);
    const auto repeat = inspect("repeat.mzt", false, false);
    const auto contents = [](const auto &path) {
        std::ifstream input(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    require(contents(archive) == contents(repeat), "Unchanged artwork export is nondeterministic");

    owner.reset();
    for (const auto &input : {archive, share}) {
        const auto restored = take(HistoryPath::checked(AppPaths::resolveProfile(), GenerationId::mint()));
        take(await<void>([&](auto ready) {
            owner = muzaiten::test::makeProcessCoordinator(restored, DomainOpen::InitializePair, ready);
        }));
        const auto imported = take(await<PortableImportOutcome>([&](auto done) {
            take(owner->submit(owner->aliveToken(), ImportPortable{input, {}}, done));
        }));
        require(imported.playlists == 1, "Playlist import failed");
        inspect(input == archive ? "restored.mzt" : "reshared.mzt", input == share, input == share);
        owner.reset();
    }
}

void exerciseQueues()
{
    // Queue commands own their history and frontier without invalidating
    // catalogue readers. Ring eviction, cursor writes and lookup are public.
    nt::TempDir scratch;
    require(scratch.isValid(), "Private queue test root missing");
    nt::ScopedEnv stateEnv("MUZAITEN_STATE_ROOT", scratch.pathString());
    const auto pair = take(HistoryPath::checked(AppPaths::resolveProfile(), GenerationId::mint()));
    const auto &path = pair.corePath();
    auto owner = muzaiten::test::ProcessCoordinator{};
    take(await<void>([&](auto ready) { owner = muzaiten::test::makeProcessCoordinator(pair, DomainOpen::InitializePair, ready); }));
    unsigned changes = 0;
    owner->observeQueueChanges(owner->aliveToken(), [&](bool) { ++changes; });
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

        // Non-display private hints (media_uri, url, non-path local_hint) must also reject stream URLs.
        auto badHint = object();
        setMember(badHint, "media_uri", stringValue(std::string(scheme) + "://example.invalid/stream.mp3"));
        const auto rejectedHint = submit(*owner, {std::string("hint-") + scheme, QueueCommand{ReplaceCurrentQueue{
            QueueMetadata{.key = "queue:rejected-hint"},
            {{{}, inputs.front().value, encodeRecord(badHint)}}}}, {}});
        require(!rejectedHint && rejectedHint.error().code == CoreErrorCode::Rejected
            && rejectedHint.error().detail == "Stream URLs cannot be saved in queues",
            "Queue persisted a stream URL in privateHints.media_uri");

        auto badLocalHint = object();
        setMember(badLocalHint, "local_hint", stringValue(std::string(scheme) + "://example.invalid/stream.mp3"));
        const auto rejectedLocalHint = submit(*owner, {std::string("local-hint-") + scheme, QueueCommand{ReplaceCurrentQueue{
            QueueMetadata{.key = "queue:rejected-local-hint"},
            {{{}, inputs.front().value, encodeRecord(badLocalHint)}}}}, {}});
        require(!rejectedLocalHint && rejectedLocalHint.error().code == CoreErrorCode::Rejected
            && rejectedLocalHint.error().detail == "Stream URLs cannot be saved in queues",
            "Queue persisted a stream URL in privateHints.local_hint");
    }

    // Secret keys must remain strictly rejected everywhere, including inside display and private hints.
    {
        auto secretHint = object();
        setMember(secretHint, "access_token", stringValue("secret-value"));
        const auto rejectedSecret = submit(*owner, {"secret-hint", QueueCommand{ReplaceCurrentQueue{
            QueueMetadata{.key = "queue:rejected-secret"},
            {{{}, inputs.front().value, encodeRecord(secretHint)}}}}, {}});
        require(!rejectedSecret && rejectedSecret.error().code == CoreErrorCode::Rejected
            && rejectedSecret.error().detail == "Credentials cannot be saved in queues",
            "Queue persisted a credential key in privateHints");
    }

    // Display metadata and absolute local filesystem paths containing http:// or https:// must save cleanly.
    {
        auto displayUrlBody = decodeRecord(inputs.front().value.body);
        auto *disp = editMember(displayUrlBody, "display");
        setMember(*disp, "title", stringValue("Live https://example.invalid/watch?v=123"));
        setMember(*disp, "artist", stringValue("Artist http://example.invalid/artist"));
        setMember(*disp, "album", stringValue("Album https://example.invalid/album"));
        auto displayHints = object();
        setMember(displayHints, "source_attribution", stringValue("Via https://example.invalid/source"));
        setMember(displayHints, "supplied_title", stringValue("Live https://example.invalid/watch?v=123"));
        setMember(displayHints, "local_hint", stringValue("/music/https://example.invalid/track.flac"));
        const auto acceptedDisplay = submit(*owner, {"display-url-ok", QueueCommand{SaveNamedQueue{
            QueueMetadata{.key = "queue:display-url", .name = "Display URL"},
            {{{}, {encodeRecord(displayUrlBody)}, encodeRecord(displayHints)}}}}, {}});
        require(acceptedDisplay.has_value(), "Queue rejected display metadata containing a URL");
        const auto checkReader = take(CoreStore::open(path));
        const auto savedDisplay = take(checkReader.queueDocument("queue:display-url"));
        require(savedDisplay && savedDisplay->occurrences.size() == 1, "Saved display URL queue missing");
        const auto *savedDisp = member(savedDisplay->occurrences.front().body, "display");
        require(textMember(*savedDisp, "title") == "Live https://example.invalid/watch?v=123",
            "Display title containing URL was altered");
        require(textMember(savedDisplay->occurrences.front().privateHints, "local_hint")
            == "/music/https://example.invalid/track.flac",
            "Absolute local_hint containing URL was altered");
        take(submit(*owner, {"remove-display-url", QueueCommand{RemoveQueueSnapshots{{*acceptedDisplay->playlistId}}}, {}}));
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
    const auto coreFile = std::filesystem::path(path.profilePaths().data) / "generations"
        / path.generationId().text() / "core.sqlite";
    detail::Database sql(coreFile, false, true);
    detail::Query former(sql, R"(SELECT count(*) FROM occurrence o JOIN identity i ON i.rid=o.playlist_rid
        WHERE o.current=0 AND i.public_id=?1)", *current.playlistId);
    require(former.next() && former.integer(0) == 3, "Removed current occurrences did not become former rows");
}

void seedPlaylist(const char *root, const char *generation)
{
    ::setenv("MUZAITEN_STATE_ROOT", root, 1);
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
    muzaiten::native::EventLoop loop;
    muzaiten::native::EventLoopScope loopScope(&loop);
    try {
        if (argc == 4 && std::string_view(argv[1]) == "--seed-playlist") seedPlaylist(argv[2], argv[3]);
        else if (argc == 2 && std::string_view(argv[1]) == "--queues") exerciseQueues();
        else {
            exercise();
            exerciseSaves();
            exerciseArtworkExport();
        }
    } catch (const CoreError &error) {
        std::cerr << error.detail << '\n';
        return 1;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
