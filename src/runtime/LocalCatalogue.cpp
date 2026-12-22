#include "runtime/LocalCatalogue.h"

#include "core/FileRatingObservation.h"

#include "domain/DomainCommands.h"
#include "musicdata/TransformRecords.h"

#include "db/AsyncStoreWorker.h"
#include "db/Database.h"
#include "native/Crypto.h"
#include "native/SqliteDb.h"
#include "musicdata/CodecError.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TypeId.h"
#include "runtime/CoreErrorClassify.h"
#include "scanner/TagRating.h"
#include "native/BinaryStream.h"
#include "native/LruCache.h"
#include "scanner/TagReader.h"
#include <QSet>
#include <QVarLengthArray>
#include <algorithm>
#include <array>
#include <chrono>
#include <tuple>

namespace LocalCatalogue {
using namespace muzaiten::domain;

namespace {
template<class T>
T requireRead(CoreResult<T> result, const QString &operation = QStringLiteral("local_catalogue"))
{
    if (!result) throw AsyncStoreRejection(Async::errorFromCore(result.error(), operation));
    if constexpr (!std::is_void_v<T>) return std::move(*result);
}

bool validConnectionTypeId(const QString &value)
{
    if (value.isEmpty()) return false;
    try {
        const auto raw = value.toStdString();
        const auto parsed = muzaiten::musicdata::TypeId::parse(raw);
        return parsed.prefix == "connection" && parsed.format() == raw;
    } catch (const muzaiten::musicdata::CodecError &) {
        return false;
    }
}

} // namespace

PlaylistOccurrenceInput playlistInput(const PlaylistItem &item, bool replaceMatch, bool queryChanged)
{
    using namespace muzaiten::musicdata;
    const bool isNew = item.coreBody.isEmpty();
    auto value = isNew ? object() : decodeRecord(ByteView{
        reinterpret_cast<const std::uint8_t *>(item.coreBody.constData()), static_cast<std::size_t>(item.coreBody.size())});
    eraseMember(value, "id");
    const auto setText = [](Value &body, std::string_view name, const QString &text) {
        setMember(body, name, stringValue(text.toStdString()));
    };
    bool filledTitle = false;
    bool filledArtist = false;
    bool filledAlbum = false;
    bool filledDuration = false;
    if (isNew || replaceMatch) {
        auto display = object();
        setText(display, "title", item.titleSnapshot);
        setText(display, "artist", item.artistSnapshot);
        setText(display, "album", item.albumSnapshot);
        setMember(display, "duration_ms", Value{static_cast<std::uint64_t>(std::max<qint64>(0, item.durationMs))});
        setMember(value, "display", std::move(display));
        const bool resolved = !item.recordingId.isEmpty();
        setMember(value, "recording", resolved ? stringValue(item.recordingId.toStdString()) : Value{});
        setMember(value, "status", stringValue(resolved ? "resolved" :
            item.status == PlaylistItemStatus::Missing ? "missing" : "unresolved"));
        if (item.boundSourceId.isEmpty()) eraseMember(value, "bound_to");
        else setText(value, "bound_to", item.boundSourceId);
        if (replaceMatch) {
            eraseMember(value, "connection");
            eraseMember(value, "source");
        }
        const bool publicListing = item.extensionListing && !item.extensionListing->accountScoped;
        if (!item.localFile && !item.boundSourceId.startsWith(QLatin1String("file_"))
            && !publicListing && validConnectionTypeId(item.connectionId)) {
            setText(value, "connection", item.connectionId);
        }
    } else {
        auto *existingDisplay = editMember(value, "display");
        if (!existingDisplay || !get<Value::Map>(existingDisplay)) {
            auto display = object();
            setText(display, "title", item.titleSnapshot);
            setText(display, "artist", item.artistSnapshot);
            setText(display, "album", item.albumSnapshot);
            setMember(display, "duration_ms", Value{static_cast<std::uint64_t>(std::max<qint64>(0, item.durationMs))});
            setMember(value, "display", std::move(display));
            filledTitle = !item.titleSnapshot.isEmpty();
            filledArtist = !item.artistSnapshot.isEmpty();
            filledAlbum = !item.albumSnapshot.isEmpty();
            filledDuration = item.durationMs > 0;
        } else {
            if (!member(*existingDisplay, "title")) setText(*existingDisplay, "title", QString{});
            if (!member(*existingDisplay, "artist")) setText(*existingDisplay, "artist", QString{});
            if (!member(*existingDisplay, "album")) setText(*existingDisplay, "album", QString{});
            if (!member(*existingDisplay, "duration_ms")) setMember(*existingDisplay, "duration_ms", Value{std::uint64_t{0}});
            const auto canFillText = [](std::string_view stored, const QString &incoming,
                                        const std::optional<QString> &prevSupplied) {
                if (incoming.isEmpty()) return false;
                const std::string want = incoming.toStdString();
                if (stored == want) return false;
                return stored.empty() || (prevSupplied && stored == prevSupplied->toStdString());
            };
            const auto canFillDuration = [](std::uint64_t stored, qint64 incoming,
                                            const std::optional<qint64> &prevSupplied) {
                if (incoming <= 0) return false;
                const auto want = static_cast<std::uint64_t>(incoming);
                if (stored == want) return false;
                return stored == 0
                    || (prevSupplied && *prevSupplied > 0
                        && stored == static_cast<std::uint64_t>(*prevSupplied));
            };
            const auto existingTitle = textMember(*existingDisplay, "title");
            const auto existingArtist = textMember(*existingDisplay, "artist");
            const auto existingAlbum = textMember(*existingDisplay, "album");
            const auto *existingDurPtr = get<std::uint64_t>(member(*existingDisplay, "duration_ms"));
            const std::uint64_t existingDur = existingDurPtr ? *existingDurPtr : 0;
            filledTitle = canFillText(existingTitle, item.titleSnapshot, item.extensionSuppliedDisplay.title);
            filledArtist = canFillText(existingArtist, item.artistSnapshot, item.extensionSuppliedDisplay.artist);
            filledAlbum = canFillText(existingAlbum, item.albumSnapshot, item.extensionSuppliedDisplay.album);
            filledDuration = canFillDuration(existingDur, item.durationMs, item.extensionSuppliedDisplay.durationMs);
            if (filledTitle) setText(*existingDisplay, "title", item.titleSnapshot);
            if (filledArtist) setText(*existingDisplay, "artist", item.artistSnapshot);
            if (filledAlbum) setText(*existingDisplay, "album", item.albumSnapshot);
            if (filledDuration)
                setMember(*existingDisplay, "duration_ms", Value{static_cast<std::uint64_t>(item.durationMs)});
        }
    }
    if (isNew && !item.sourceText.isEmpty()) setText(value, "text", item.sourceText);

    // Keep private and personal data out of unclassified occurrence.extensions.
    // On match replacement, also strip stale match-bound extension residue.
    if (auto *extensions = editMember(value, "extensions"); extensions && get<Value::Map>(extensions)) {
        if (replaceMatch) {
            eraseMember(value, "extensions");
        } else {
            if (auto *details = editMember(*extensions, "org.muzaiten"); details && get<Value::Map>(details)) {
                for (const auto key : {"comment", "query", "external_id", "added_at", "modified_at", "queue"})
                    eraseMember(*details, key);
                if (get<Value::Map>(details)->empty()) eraseMember(*extensions, "org.muzaiten");
            }
            if (auto *legacy = editMember(*extensions, "org.muzaiten.legacy-source.v1");
                legacy && get<Value::Map>(legacy)) {
                eraseMember(*legacy, "path");
                eraseMember(*legacy, "comment");
                if (get<Value::Map>(legacy)->empty()) eraseMember(*extensions, "org.muzaiten.legacy-source.v1");
            }
            eraseMember(*extensions, "org.muzaiten.legacy-occurrence");
            eraseMember(*extensions, "org.muzaiten.queue");
            if (get<Value::Map>(extensions)->empty()) eraseMember(value, "extensions");
        }
    }

    PlaylistOccurrencePrivateMetadata meta;
    if (isNew || (replaceMatch && queryChanged)) meta.query = item.query.toStdString();
    if (isNew) {
        if (!item.externalId.isEmpty()) meta.externalId = item.externalId.toStdString();
        meta.addedAt = std::max<qint64>(0, item.addedAt);
    }
    meta.modifiedAt = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    meta.clearCandidates = replaceMatch;
    if (replaceMatch) meta.clearExtensionOrigin = true;
    if (!item.localFile && !item.boundSourceId.startsWith(QLatin1String("file_"))) {
        if (const auto ref = MediaRef::fromUri(item.trackPath)) {
            meta.extensionId = ref->extensionId.toStdString();
            meta.mediaUri = item.trackPath.toStdString();
        } else if (isExtensionMedia(item.trackPath) || item.trackPath.startsWith(QLatin1String("ext:"))) {
            meta.mediaUri = item.trackPath.toStdString();
        }
        if (item.extensionListing) {
            if (!item.extensionListing->service.isEmpty())
                meta.service = item.extensionListing->service.toStdString();
            if (!item.extensionListing->key.isEmpty())
                meta.serviceKey = item.extensionListing->key.toStdString();
            if ((!meta.extensionId || meta.extensionId->empty()) && !item.extensionListing->ownerExtension.isEmpty())
                meta.extensionId = item.extensionListing->ownerExtension.toStdString();
        }
        const bool isExtItem = meta.extensionId.has_value() || meta.service.has_value()
            || meta.serviceKey.has_value() || meta.mediaUri.has_value()
            || item.boundSourceId.startsWith(QLatin1String("listing_"));
        if (isExtItem) {
            if (filledTitle) meta.suppliedTitle = item.titleSnapshot.toStdString();
            if (filledArtist) meta.suppliedArtist = item.artistSnapshot.toStdString();
            if (filledAlbum) meta.suppliedAlbum = item.albumSnapshot.toStdString();
            if (filledDuration) meta.suppliedDurationMs = item.durationMs;
        }
    }

    return {
        encodeRecord(value),
        item.comment.toStdString(),
        std::move(meta),
    };
}

QString representablePath(std::string_view native)
{
    if (native.empty()) return {};
    bool pureAscii = true;
    for (const char ch : native) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte == 0 || byte >= 0x80) {
            pureAscii = false;
            break;
        }
    }
    if (pureAscii) return QString::fromLatin1(native.data(), static_cast<qsizetype>(native.size()));
    const QByteArray bytes = QByteArray::fromRawData(native.data(), static_cast<qsizetype>(native.size()));
    const auto path = QString::fromUtf8(bytes);
    return path.toUtf8() == bytes ? path : QString{};
}

std::optional<std::vector<std::string>> configuredLocalRoots(const Database &library, const QString &directory)
{
    muzaiten::native::SqliteErrorCapture failures;
    const auto configured = library.localExplorerScope(directory);
    if (!failures.error().empty())
        throw AsyncStoreRejection(Async::classifyStorageMessage(QString::fromStdString(failures.error()), QStringLiteral("local_roots")));
    if (!configured) return std::nullopt;

    std::vector<std::string> enabled;
    enabled.reserve(configured->size());
    for (const auto &root : *configured) enabled.push_back(root.toStdString());
    // A containing enabled root covers any nested enabled source.
    std::ranges::sort(enabled, {}, &std::string::size);
    std::vector<std::string> visible;
    for (auto &root : enabled) {
        if (std::ranges::none_of(visible, [&root](const auto &parent) {
            return root == parent || root.starts_with(parent == "/" ? parent : parent + '/');
        })) visible.push_back(std::move(root));
    }
    return visible;
}

std::pair<Track, MetadataBlob::FullMetadata> projectLocalFile(const LocalDirectoryFile &file, const QString &path)
{
    const qsizetype lastSlash = path.lastIndexOf(u'/');
    const QString filename = lastSlash >= 0 ? path.mid(lastSlash + 1) : path;
    const QString parentDir = lastSlash > 0 ? path.left(lastSlash)
        : (lastSlash == 0 ? QStringLiteral("/") : QString{});
    const qsizetype lastDot = filename.lastIndexOf(u'.');
    const QString suffix = lastDot > 0 ? filename.mid(lastDot + 1).toLower() : QString{};
    Track track;
    track.path = path;
    track.filename = filename;
    track.parentDir = parentDir;
    track.fileSize = file.signature.size;
    track.fileMtime = file.signature.mtimeSeconds;
    track.codec = suffix;
    track.durationMs = file.durationMs;
    track.localFile = LocalFileIdentity{
        QString::fromUtf8(file.id.data(), file.id.size()), file.placementVersion, file.observed, file.adHoc};
    MetadataBlob::FullMetadata tags;
    if (!file.archive.empty()) {
        const auto archive = QByteArray::fromRawData(reinterpret_cast<const char *>(file.archive.data()), file.archive.size());
        constexpr qint64 maxCaptureBytes = 256 * 1024;
        auto captured = MetadataBlob::decodeChecked(archive, file.archiveSize, maxCaptureBytes);
        if (!captured) {
            Async::Error err;
            err.kind = Async::ErrorKind::MalformedData;
            err.code = Async::errorKindCode(err.kind);
            err.operation = QStringLiteral("project_local_file");
            err.resourceKind = QStringLiteral("metadata_capture");
            err.message = QStringLiteral("Invalid local file capture");
            throw AsyncStoreRejection(std::move(err));
        }
        tags = std::move(*captured);
        TagReader::applyCapturedTags(track, tags);
        if (const auto exact = muzaiten::observeFileRating(tags).value) {
            track.rating0To100 = *exact;
            track.effectiveRating0To100 = *exact;
        }
    }
    return std::make_pair(std::move(track), std::move(tags));
}

Track projectLocalSummary(const CoreStore::LocalFileSummaryRow &file, const QString &path)
{
    if (!file.hasSummary) {
        LocalDirectoryFile dirFile{file.path, file.fileId, file.placementVersion, file.signature, false,
            file.observed, file.archive, file.archiveSize, file.durationMs, file.recording, false};
        return projectLocalFile(dirFile, path).first;
    }
    const qsizetype lastSlash = path.lastIndexOf(u'/');
    const QString filename = lastSlash >= 0 ? path.mid(lastSlash + 1) : path;
    const QString parentDir = lastSlash > 0 ? path.left(lastSlash)
        : (lastSlash == 0 ? QStringLiteral("/") : QString{});
    const qsizetype lastDot = filename.lastIndexOf(u'.');
    const QString suffix = lastDot > 0 ? filename.mid(lastDot + 1).toLower() : QString{};
    const auto utf8 = [](std::string_view value) {
        return value.empty() ? QString{} : QString::fromUtf8(value.data(), static_cast<qsizetype>(value.size()));
    };
    Track track;
    track.path = path;
    track.filename = filename;
    track.parentDir = parentDir;
    track.fileSize = file.signature.size;
    track.fileMtime = file.signature.mtimeSeconds;
    track.durationMs = file.durationMs;
    track.localFile = LocalFileIdentity{utf8(file.fileId), file.placementVersion, file.observed, false};
    track.title = utf8(file.title);
    track.artistName = utf8(file.artistName);
    track.albumArtistName = utf8(file.albumArtistName);
    track.albumTitle = utf8(file.albumTitle);
    track.titleSort = utf8(file.titleSort);
    track.artistSort = utf8(file.artistSort);
    track.albumArtistSort = utf8(file.albumArtistSort);
    track.albumSort = utf8(file.albumSort);
    track.date = utf8(file.date);
    track.originalDate = utf8(file.originalDate);
    track.trackNumber = file.trackNumber;
    track.discNumber = file.discNumber;
    track.sampleRateHz = file.sampleRateHz;
    track.bitrateKbps = file.bitrateKbps;
    track.channels = file.channels;
    track.bitDepth = file.bitDepth;
    const QString capturedCodec = utf8(file.codec);
    track.codec = capturedCodec.isEmpty() ? suffix : capturedCodec;
    track.rating0To100 = file.fileRating;
    track.effectiveRating0To100 = file.fileRating;
    if (file.hasRadioSummary) {
        track.musicBrainz.recordingId = utf8(file.mbRecordingId);
        track.musicBrainz.releaseGroupId = utf8(file.mbReleaseGroupId);
    }
    return track;
}

int capturedFileRating(muzaiten::musicdata::ByteView rawArchive, qint64 archiveSize)
{
    if (rawArchive.empty() || archiveSize <= 0) return Rating::unset;
    const auto archive = QByteArray::fromRawData(reinterpret_cast<const char *>(rawArchive.data()),
        static_cast<qsizetype>(rawArchive.size()));
    constexpr qint64 maxCaptureBytes = 256 * 1024;
    auto captured = MetadataBlob::decodeChecked(archive, archiveSize, maxCaptureBytes);
    if (!captured) {
        Async::Error err;
        err.kind = Async::ErrorKind::MalformedData;
        err.code = Async::errorKindCode(err.kind);
        err.operation = QStringLiteral("project_local_file");
        err.resourceKind = QStringLiteral("metadata_capture");
        err.message = QStringLiteral("Invalid local file capture");
        throw AsyncStoreRejection(std::move(err));
    }
    return MetadataBlob::summarizeCaptured(*captured, {}).rating0To100;
}

namespace {
QString displayText(std::string_view text)
{
    return QString::fromUtf8(text.data(), static_cast<qsizetype>(text.size()));
}

namespace musicdata = muzaiten::musicdata;
using musicdata::Value;
using musicdata::member;
using musicdata::textMember;

const Value *editionField(const LocalEdition &edition, std::string_view name)
{
    // A concrete held edition supplies its own layout and credits. Where the
    // body has no value, use the installation-trusted metadata projection.
    if (const auto *held = member(edition.layout, name); held && !std::holds_alternative<std::monostate>(held->data))
        return held;
    const auto found = std::ranges::find(edition.metadata.fields, name, &MetadataField::name);
    return found == edition.metadata.fields.end() || !found->conflicts.empty() ? nullptr : &found->value;
}

int slotPosition(const Value &body)
{
    const auto *position = musicdata::get<std::uint64_t>(member(body, "position"));
    return position && std::in_range<int>(*position) ? static_cast<int>(*position) : 0;
}

struct BrowseCreditEntry {
    QString id;
    QString canonical;
    QString name;
};

struct BrowseCredits {
    QString label;
    QStringList ids;
    QStringList canonical;
    QVector<BrowseCreditEntry> entries;
};

constexpr qsizetype allocationOverhead = 2 * sizeof(void *);
constexpr qsizetype mapNodeOverhead = 4 * sizeof(void *) + sizeof(QString);

qsizetype textBytes(const QString &value)
{
    return value.capacity() ? allocationOverhead + (value.capacity() + 1) * sizeof(QChar) : 0;
}

qsizetype textBytes(const QByteArray &value)
{
    return value.capacity() ? allocationOverhead + value.capacity() + 1 : 0;
}

qsizetype textBytes(const QStringList &values)
{
    qsizetype bytes = values.capacity() ? allocationOverhead + values.capacity() * sizeof(QString) : 0;
    for (const auto &value : values) bytes += textBytes(value);
    return bytes;
}

struct ArtistAliasLookup {
    LocalArtistAliases preloaded;
    muzaiten::native::LruCache<QString, QString> fallback;

    ArtistAliasLookup(CoreStore &core, qsizetype budget, const std::function<bool()> &cancelled)
        : preloaded(requireRead(core.localArtistAliases(static_cast<std::size_t>(budget), cancelled))),
          fallback(preloaded.complete ? 0u : static_cast<size_t>(std::max<qsizetype>(0, budget))) {}

    QString canonical(std::string_view nativeId, const QString &id, CoreStore &core)
    {
        if (preloaded.complete && nativeId.starts_with("artist_")) {
            const auto found = preloaded.canonical.find(nativeId);
            return found == preloaded.canonical.end() ? id : displayText(found->second);
        }
        if (const auto *cached = fallback.object(id)) return *cached;
        auto resolved = displayText(requireRead(core.localArtistCanonical(nativeId)));
        if (resolved == id) resolved = id;
        const auto cost = static_cast<size_t>(mapNodeOverhead + sizeof(QString) + textBytes(id) + textBytes(resolved));
        fallback.insert(id, resolved, cost);
        return resolved;
    }
};

BrowseCredits browseCredits(const Value *value, CoreStore &core, ArtistAliasLookup &aliases)
{
    BrowseCredits result;
    QString join;
    for (const auto &credit : musicdata::items(value)) {
        const auto nativeId = textMember(credit, "artist");
        const auto id = displayText(nativeId);
        auto name = displayText(textMember(credit, "name"));
        if (id.isEmpty()) continue;
        if (name.isEmpty()) {
            const auto held = requireRead(core.find(nativeId));
            if (held) name = displayText(textMember(musicdata::decodeRecord(held->body), "name"));
        }
        auto canonical = aliases.canonical(nativeId, id, core);
        const QString storedId = canonical == id ? canonical : id;
        result.ids.push_back(storedId);
        result.canonical.push_back(canonical);
        result.entries.push_back({storedId, std::move(canonical), name});
        result.label += join + name;
        const auto *separator = musicdata::get<std::string>(member(credit, "join"));
        join = separator ? displayText(*separator) : QStringLiteral("; ");
    }
    return result;
}

struct EditionSummary {
    struct Slot {
        QString id;
        int medium = 0, position = 0;
        QString title;
    };

    QString title, released, originalReleased;
    BrowseCredits credits;
    QVector<Slot> layout;
};

QString browseText(const Value *field)
{
    const auto *text = musicdata::get<std::string>(field);
    return text ? displayText(*text) : QString{};
}

struct BrowseBudget {
    qsizetype totalLimit = 128 * 1024 * 1024;
    qsizetype cacheOverhead = 0;
    qsizetype indexLimit = 0;
    qsizetype spent = 0;

    void spend(qsizetype bytes)
    {
        spent += bytes;
        if (spent > indexLimit) {
            Async::Error err;
            err.kind = Async::ErrorKind::BudgetRefused;
            err.code = Async::errorKindCode(err.kind);
            err.operation = QStringLiteral("browse_catalogue");
            err.resourceKind = QStringLiteral("memory");
            err.unit = QStringLiteral("bytes");
            err.budget = static_cast<qint64>(totalLimit);
            err.observed = static_cast<qint64>(spent + cacheOverhead);
            err.message = QStringLiteral("The local catalogue exceeds the browse memory limit");
            throw AsyncStoreRejection(std::move(err));
        }
    }
};

EditionSummary summarizeLayoutSlot(const Value &layout, std::string_view targetSlot, CoreStore &core,
    ArtistAliasLookup &aliases, EditionSummary::Slot &slotOut, const std::function<bool()> &cancelled)
{
    const auto field = [&](std::string_view name) -> const Value * {
        const auto *held = member(layout, name);
        return held && !std::holds_alternative<std::monostate>(held->data) ? held : nullptr;
    };
    EditionSummary summary;
    summary.title = browseText(field("title"));
    summary.released = browseText(field("released"));
    summary.originalReleased = browseText(field("original_released"));
    summary.credits = browseCredits(field("credits"), core, aliases);
    for (const auto &medium : musicdata::items(member(layout, "media"))) {
        const int medPos = slotPosition(medium);
        for (const auto &track : musicdata::items(member(medium, "tracks"))) {
            if (cancelled()) return {};
            const auto trackId = textMember(track, "id");
            if (trackId == targetSlot) {
                slotOut = {displayText(trackId), medPos, slotPosition(track), displayText(textMember(track, "title"))};
                return summary;
            }
        }
    }
    return summary;
}

EditionSummary summarizeEdition(CoreStore &core, std::string_view release, ArtistAliasLookup &aliases,
    const std::function<bool()> &cancelled)
{
    const auto edition = requireRead(core.localEdition(release, {{}, cancelled}));
    EditionSummary summary;
    summary.title = browseText(editionField(edition, "title"));
    summary.released = browseText(editionField(edition, "released"));
    summary.originalReleased = browseText(editionField(edition, "original_released"));
    summary.credits = browseCredits(editionField(edition, "credits"), core, aliases);
    for (const auto &medium : musicdata::items(member(edition.layout, "media"))) {
        for (const auto &track : musicdata::items(member(medium, "tracks"))) {
            if (cancelled()) return {};
            summary.layout.push_back({displayText(textMember(track, "id")), slotPosition(medium), slotPosition(track),
                displayText(textMember(track, "title"))});
        }
    }
    std::ranges::sort(summary.layout, {}, &EditionSummary::Slot::id);
    return summary;
}

qsizetype editionBytes(const QString &id, const EditionSummary &edition)
{
    qsizetype bytes = mapNodeOverhead + sizeof(EditionSummary) + textBytes(id) + textBytes(edition.title)
        + textBytes(edition.released) + textBytes(edition.originalReleased) + textBytes(edition.credits.label)
        + textBytes(edition.credits.ids) + textBytes(edition.credits.canonical)
        + edition.credits.entries.capacity() * sizeof(BrowseCreditEntry)
        + edition.layout.capacity() * sizeof(EditionSummary::Slot);
    for (const auto &entry : edition.credits.entries)
        bytes += textBytes(entry.id) + textBytes(entry.canonical) + textBytes(entry.name);
    for (const auto &slot : edition.layout)
        bytes += textBytes(slot.id) + textBytes(slot.title);
    return bytes;
}

QString foldBrowseLabel(const QString &text)
{
    return text.simplified().normalized(QString::NormalizationForm_C).toCaseFolded();
}

QString extractYear(const QString &date)
{
    const QString trimmed = date.trimmed();
    if (trimmed.size() < 4) return {};
    for (int i = 0; i < 4; ++i) {
        const QChar c = trimmed.at(i);
        if (c < u'0' || c > u'9') return {};
    }
    const QString year = trimmed.left(4);
    return year == QLatin1String("0000") ? QString{} : year;
}

struct SidebarGroup {
    QString key;
    QString name;
    QString detail;
};

template<class Fold>
QVector<SidebarGroup> splitCreditGroups(const BrowseCredits &credits, bool foldUnaliased, const QString &dir, Fold &&fold)
{
    QVector<SidebarGroup> groups;
    if (credits.entries.isEmpty()) {
        groups.push_back({QStringLiteral("core-unknown-artist"), QStringLiteral("Unknown artist"), {}});
        return groups;
    }
    QSet<QString> seen;
    groups.reserve(credits.entries.size());
    for (const auto &entry : credits.entries) {
        const QString folded = foldUnaliased && entry.id == entry.canonical ? fold(entry.name) : QString{};
        const QString key = !folded.isEmpty()
            ? QStringLiteral("core-obs-artist/") + folded
            : QStringLiteral("core-artist/") + entry.canonical;
        if (credits.entries.size() > 1) {
            if (seen.contains(key)) continue;
            seen.insert(key);
        }
        QString detail = dir;
        if (!entry.id.isEmpty()) detail += u'\n' + entry.id;
        groups.push_back({key, entry.name.isEmpty() ? QStringLiteral("Unknown artist") : entry.name, std::move(detail)});
    }
    return groups;
}

template<class Fold>
QVector<SidebarGroup> combinedCreditGroups(const BrowseCredits &credits, bool foldUnaliased, const QString &dir, Fold &&fold)
{
    if (credits.canonical.isEmpty())
        return {{QStringLiteral("core-unknown-artist"), QStringLiteral("Unknown artist"), {}}};
    const QString folded = foldUnaliased && credits.ids == credits.canonical ? fold(credits.label) : QString{};
    const QString key = !folded.isEmpty()
        ? QStringLiteral("core-obs-artist/") + folded
        : QStringLiteral("core-artist/") + credits.canonical.join(u'/');
    QString detail = dir;
    if (!credits.ids.isEmpty()) detail += u'\n' + credits.ids.join(QStringLiteral(", "));
    return {{key, credits.label.isEmpty() ? QStringLiteral("Unknown artist") : credits.label, std::move(detail)}};
}

bool sameCborValue(const Value &a, const Value &b)
{
    if (a.data.index() != b.data.index()) return false;
    return std::visit([&](const auto &lhs) -> bool {
        using T = std::decay_t<decltype(lhs)>;
        const auto &rhs = std::get<T>(b.data);
        if constexpr (std::is_same_v<T, std::monostate>) {
            return true;
        } else if constexpr (std::is_same_v<T, musicdata::Negative>) {
            return lhs.argument == rhs.argument;
        } else if constexpr (std::is_same_v<T, Value::Array>) {
            if (lhs.size() != rhs.size()) return false;
            for (std::size_t i = 0; i < lhs.size(); ++i)
                if (!sameCborValue(lhs[i], rhs[i])) return false;
            return true;
        } else if constexpr (std::is_same_v<T, Value::Map>) {
            if (lhs.size() != rhs.size()) return false;
            for (std::size_t i = 0; i < lhs.size(); ++i)
                if (!sameCborValue(lhs[i].first, rhs[i].first) || !sameCborValue(lhs[i].second, rhs[i].second))
                    return false;
            return true;
        } else if constexpr (std::is_same_v<T, musicdata::Tag>) {
            return lhs.number == rhs.number && static_cast<bool>(lhs.item) == static_cast<bool>(rhs.item)
                && (!lhs.item || sameCborValue(*lhs.item, *rhs.item));
        } else {
            return lhs == rhs;
        }
    }, a.data);
}

bool sameOptionalCborValue(const Value *a, const Value *b)
{
    if (a == b) return true;
    if (!a || !b) return false;
    return sameCborValue(*a, *b);
}

// Artist and album coordinates are shared. Reconstruct the UTF-16 identity
// for sources selected by a track or search read.
enum EvidenceField : quint8 {
    AlbumRelease = 1,
    CommonAlbumArtists = 2,
    ObservedRecording = 4,
    OriginalRecording = 8
};

void writeUtf8Id(muzaiten::native::BinaryWriter &out, const QString &id)
{
    const QByteArray bytes = id.toUtf8();
    out.writeBe32(static_cast<uint32_t>(bytes.size()));
    out.writeBytes(bytes.constData(), static_cast<size_t>(bytes.size()));
}

void writeUtf8Ids(muzaiten::native::BinaryWriter &out, const QStringList &ids)
{
    out.writeBe32(static_cast<uint32_t>(ids.size()));
    for (const auto &id : ids) writeUtf8Id(out, id);
}

void writeUtf8Ids(muzaiten::native::BinaryWriter &out, const std::vector<std::string> &ids)
{
    out.writeBe32(static_cast<uint32_t>(ids.size()));
    for (const auto &id : ids) {
        out.writeBe32(static_cast<uint32_t>(id.size()));
        out.writeBytes(id);
    }
}

QByteArray packBrowseEvidence(const LocalCatalogueIdentity &identity, const BrowseAlbum &album, const SourceBinding *binding)
{
    quint8 shared = 0;
    if (identity.release == album.display.browseId) shared |= AlbumRelease;
    if (identity.albumArtists == album.commonAlbumArtists) shared |= CommonAlbumArtists;
    if (identity.recording == identity.observedRecording) shared |= ObservedRecording;
    if (identity.canonicalRecording == identity.recording) shared |= OriginalRecording;
    muzaiten::native::BinaryWriter out;
    out.writeU8(shared);
    writeUtf8Id(out, identity.observedRecording);
    if (!(shared & AlbumRelease)) writeUtf8Id(out, identity.release);
    if (!(shared & CommonAlbumArtists)) writeUtf8Ids(out, identity.albumArtists);
    if (!(shared & ObservedRecording)) writeUtf8Id(out, identity.recording);
    if (!(shared & OriginalRecording)) writeUtf8Id(out, identity.canonicalRecording);
    if (binding) {
        writeUtf8Ids(out, binding->links);
        writeUtf8Ids(out, binding->playsRecording);
    } else {
        out.writeBe32(0);
        out.writeBe32(0);
    }
    const auto &raw = out.bytes();
    return QByteArray(reinterpret_cast<const char *>(raw.data()), static_cast<qsizetype>(raw.size()));
}

std::string_view readUtf8View(muzaiten::native::BinaryReader &stream)
{
    uint32_t len = 0;
    std::span<const uint8_t> bytes;
    if (!stream.readBe32(len) || !stream.readBytes(len, bytes)) return {};
    return std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

QString readId(muzaiten::native::BinaryReader &stream)
{
    const auto sv = readUtf8View(stream);
    return QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size()));
}

QStringList readIds(muzaiten::native::BinaryReader &stream)
{
    uint32_t count = 0;
    if (!stream.readBe32(count)) return {};
    QStringList result;
    result.reserve(static_cast<qsizetype>(count));
    for (uint32_t i = 0; i < count; ++i) result.push_back(readId(stream));
    return result;
}

void skipId(muzaiten::native::BinaryReader &stream)
{
    uint32_t len = 0;
    if (stream.readBe32(len)) (void)stream.skip(len);
}

void skipIds(muzaiten::native::BinaryReader &stream)
{
    uint32_t count = 0;
    if (!stream.readBe32(count)) return;
    for (uint32_t i = 0; i < count; ++i) skipId(stream);
}

} // namespace

LocalCatalogueIdentity BrowseAlbum::identity(const BrowseFile &source) const
{
    muzaiten::native::BinaryReader in(source.evidence.constData(), static_cast<size_t>(source.evidence.size()));
    uint8_t shared = 0;
    (void)in.readU8(shared);
    LocalCatalogueIdentity result;
    result.artistKey = artistKey;
    result.albumKey = display.browseId;
    result.slot = QString::fromUtf8(source.slot);
    result.observedRecording = readId(in);
    result.release = shared & AlbumRelease ? display.browseId : readId(in);
    result.albumArtists = shared & CommonAlbumArtists ? commonAlbumArtists : readIds(in);
    result.recording = shared & ObservedRecording ? result.observedRecording : readId(in);
    result.canonicalRecording = shared & OriginalRecording ? result.recording : readId(in);
    result.sourceLinks = readIds(in);
    result.playLinks = readIds(in);
    return result;
}

std::string BrowseAlbum::recordingId(const BrowseFile &source) const
{
    muzaiten::native::BinaryReader in(source.evidence.constData(), static_cast<size_t>(source.evidence.size()));
    uint8_t shared = 0;
    (void)in.readU8(shared);
    const auto observed = readUtf8View(in);
    if (shared & ObservedRecording) return std::string(observed);
    if (!(shared & AlbumRelease)) skipId(in);
    if (!(shared & CommonAlbumArtists)) skipIds(in);
    return std::string(readUtf8View(in));
}

BrowseIndex makeBrowseIndex(CoreStore &core, LocalCatalogueRevision revision,
    std::optional<std::vector<std::string>> roots, bool showPlaceholders, const std::function<bool()> &cancelled,
    qsizetype browseBudgetBytes, BrowseGroupMode groupMode)
{
    BrowseIndex result{std::move(revision), std::move(roots), showPlaceholders, groupMode, {}, {}};
    constexpr qsizetype defaultCreditCacheBytes = 2 * 1024 * 1024;
    constexpr qsizetype defaultEditionCacheBytes = 8 * 1024 * 1024;
    const qsizetype totalBudget = std::max<qsizetype>(0, browseBudgetBytes);
    qsizetype creditCacheBytes = defaultCreditCacheBytes;
    qsizetype editionCacheBytes = defaultEditionCacheBytes;
    qsizetype indexLimit = totalBudget - creditCacheBytes - editionCacheBytes;
    if (indexLimit < 0) {
        creditCacheBytes = std::min<qsizetype>(defaultCreditCacheBytes, totalBudget / 8);
        editionCacheBytes = std::min<qsizetype>(defaultEditionCacheBytes, totalBudget / 4);
        indexLimit = std::max<qsizetype>(0, totalBudget - creditCacheBytes - editionCacheBytes);
    }
    ArtistAliasLookup aliases(core, std::max<qsizetype>(1, creditCacheBytes), cancelled);
    if (cancelled()) return {};
    muzaiten::native::LruCache<QString, EditionSummary> editions(static_cast<size_t>(std::max<qsizetype>(1, editionCacheBytes)));
    BrowseBudget budget{totalBudget, creditCacheBytes + editionCacheBytes, indexLimit, 0};
    const bool trackFiltered = groupMode == BrowseGroupMode::TrackArtist
        || groupMode == BrowseGroupMode::Genre
        || groupMode == BrowseGroupMode::Year
        || groupMode == BrowseGroupMode::Composer;
    LocalCatalogueReadOptions readOptions;
    readOptions.includeRecordingFields = groupMode == BrowseGroupMode::TrackArtist
        || groupMode == BrowseGroupMode::Genre
        || groupMode == BrowseGroupMode::Composer;
    readOptions.includeWorkFields = groupMode == BrowseGroupMode::Composer;
    QHash<QString, QHash<QString, QVector<qsizetype>>> pendingFilteredSources;
    QHash<QString, QString> foldedLabelCache;
    const auto cachedFold = [&](const QString &label) -> QString {
        if (label.isEmpty()) return {};
        const auto it = foldedLabelCache.constFind(label);
        if (it != foldedLabelCache.cend()) return it.value();
        const QString folded = foldBrowseLabel(label);
        foldedLabelCache.insert(label, folded);
        return folded;
    };
    QString prevObsDir, prevObsTitle, prevObsArtist, prevObsAlbumKey;
    Value prevObsReleaseFields;
    bool hasPrevObs = false;
    muzaiten::native::BinaryWriter obsCoordsBuf(512);
    requireRead(core.visitLocalCatalogue(result.roots, [&](LocalCatalogueFile file) {
        if (!showPlaceholders && file.observedRecording.empty()) return;
        const auto path = representablePath(file.path);
        if (path.isEmpty()) return;
        const auto fileId = QByteArray::fromStdString(file.file);
        const auto observedRecording = displayText(file.observedRecording);
        const auto observedRelease = displayText(file.observedRelease);
        const qsizetype lastSlash = path.lastIndexOf(u'/');
        const QString dir = lastSlash > 0 ? path.left(lastSlash)
            : (lastSlash == 0 ? QStringLiteral("/") : QString{});
        budget.spend(textBytes(path) + textBytes(fileId));
        bool hasEdition = false;
        QString nextObsTitle, nextObsArtist, nextObsAlbumKey;
        bool updatePrevObs = false;
        const auto add = [&](const LocalCatalogueFile::Membership *membership) {
            LocalCatalogueIdentity identity;
            identity.observedRecording = observedRecording;
            identity.recording = observedRecording;
            const EditionSummary *edition = nullptr;
            std::optional<EditionSummary> openedEdition;
            EditionSummary::Slot slot;
            if (membership) {
                const auto &source = membership->source;
                if (membership->recording != file.observedRecording)
                    identity.recording = displayText(membership->recording);
                if (membership->canonicalRecording == membership->recording)
                    identity.canonicalRecording = identity.recording;
                else if (membership->canonicalRecording == file.observedRecording)
                    identity.canonicalRecording = observedRecording;
                else
                    identity.canonicalRecording = displayText(membership->canonicalRecording);
                if (source.release) {
                    const bool isObserved = *source.release == file.observedRelease;
                    identity.release = isObserved ? observedRelease : displayText(*source.release);
                    identity.slot = displayText(source.target);
                    // A self-witnessed single-file layout is consumed here.
                    // The cache serves editions shared by multiple placements.
                    const bool reusable = !file.scannerEdition || !isObserved;
                    if (reusable) edition = editions.object(identity.release);
                    if (!edition) {
                        if (!reusable && !std::holds_alternative<std::monostate>(file.observedReleaseLayout.data)) {
                            openedEdition.emplace(summarizeLayoutSlot(file.observedReleaseLayout, source.target,
                                core, aliases, slot, cancelled));
                            if (cancelled()) return;
                            edition = &*openedEdition;
                        } else {
                            openedEdition.emplace(summarizeEdition(core, *source.release, aliases, cancelled));
                            if (cancelled()) return;
                            edition = &*openedEdition;
                            if (reusable) {
                                const auto cost = static_cast<size_t>(editionBytes(identity.release, *edition));
                                if (cost <= editions.maxCost()) {
                                    if (editions.insert(identity.release, std::move(*openedEdition), cost)) {
                                        edition = editions.object(identity.release);
                                    }
                                }
                            }
                            const auto heldSlot = std::ranges::lower_bound(edition->layout, identity.slot, {}, &EditionSummary::Slot::id);
                            if (heldSlot != edition->layout.cend() && heldSlot->id == identity.slot) slot = *heldSlot;
                        }
                    } else {
                        const auto heldSlot = std::ranges::lower_bound(edition->layout, identity.slot, {}, &EditionSummary::Slot::id);
                        if (heldSlot != edition->layout.cend() && heldSlot->id == identity.slot) slot = *heldSlot;
                    }
                }
            }
            if (!edition) identity.release = observedRelease;
            const bool sameObservation = identity.release == observedRelease;
            const auto releaseField = [&](std::string_view name) -> const Value * {
                return sameObservation ? member(file.releaseFields, name) : nullptr;
            };
            auto credits = edition ? edition->credits : BrowseCredits{};
            if (credits.ids.isEmpty()) credits = browseCredits(releaseField("credits"), core, aliases);
            identity.albumArtists = credits.ids;
            if (credits.ids.isEmpty() && sameObservation)
                credits = browseCredits(member(file.performerFields, "credits"), core, aliases);
            const auto artistLabel = cachedFold(credits.label);
            const bool scannerObservation = sameObservation && (!edition || file.scannerEdition);
            const auto albumArtistGroups = splitCreditGroups(credits, scannerObservation, dir, cachedFold);
            identity.artistKey = albumArtistGroups.first().key;
            identity.albumKey = edition ? identity.release : QStringLiteral("core-file-album/") + QString::fromUtf8(fileId);
            const auto observedTitle = browseText(releaseField("title"));
            if (scannerObservation) {
                static constexpr std::array<const char *, 6> obsFields{
                    "released", "original_released", "identifiers", "catalogue_numbers", "country", "labels"};
                bool sameAsPrev = hasPrevObs && dir == prevObsDir && observedTitle == prevObsTitle
                    && artistLabel == prevObsArtist;
                if (sameAsPrev) {
                    for (const auto *field : obsFields) {
                        if (!sameOptionalCborValue(releaseField(field), member(prevObsReleaseFields, field))) {
                            sameAsPrev = false;
                            break;
                        }
                    }
                }
                if (sameAsPrev) {
                    identity.albumKey = prevObsAlbumKey;
                } else {
                    obsCoordsBuf.clear();
                    writeUtf8Id(obsCoordsBuf, dir);
                    writeUtf8Id(obsCoordsBuf, observedTitle);
                    writeUtf8Id(obsCoordsBuf, artistLabel);
                    for (const auto *field : obsFields) {
                        if (const auto *value = releaseField(field)) {
                            const auto encoded = musicdata::encodeRecord(*value);
                            obsCoordsBuf.writeBe32(static_cast<uint32_t>(encoded.size()));
                            obsCoordsBuf.writeBytes(encoded);
                        } else {
                            obsCoordsBuf.writeBe32(0xFFFFFFFFu);
                        }
                    }
                    identity.albumKey = QStringLiteral("core-obs-album/")
                        + QString::fromStdString(muzaiten::native::sha256Hex(obsCoordsBuf.bytes()));
                    nextObsTitle = observedTitle;
                    nextObsArtist = artistLabel;
                    nextObsAlbumKey = identity.albumKey;
                    updatePrevObs = true;
                }
            }

            QVector<SidebarGroup> groups;
            switch (groupMode) {
            case BrowseGroupMode::AlbumArtist:
                groups = albumArtistGroups;
                break;
            case BrowseGroupMode::AlbumArtistCombined:
                groups = combinedCreditGroups(credits, scannerObservation, dir, cachedFold);
                break;
            case BrowseGroupMode::TrackArtist: {
                auto performers = browseCredits(member(file.performerFields, "credits"), core, aliases);
                if (performers.entries.isEmpty()) performers = credits;
                groups = splitCreditGroups(performers, true, dir, cachedFold);
                break;
            }
            case BrowseGroupMode::Genre: {
                QSet<QString> seen;
                const auto collectGenres = [&](const Value *list) {
                    for (const auto &item : musicdata::items(list)) {
                        const QString name = displayText(musicdata::asText(item)).trimmed();
                        const QString folded = cachedFold(name);
                        if (folded.isEmpty() || seen.contains(folded)) continue;
                        seen.insert(folded);
                        groups.push_back({QStringLiteral("core-genre/") + folded, name, {}});
                    }
                };
                collectGenres(member(file.performerFields, "genres"));
                collectGenres(releaseField("genres"));
                if (groups.isEmpty())
                    groups.push_back({QStringLiteral("core-unknown-genre"), QStringLiteral("Unknown genre"), {}});
                break;
            }
            case BrowseGroupMode::Year: {
                const QString originalReleased = edition && !edition->originalReleased.isEmpty()
                    ? edition->originalReleased : browseText(releaseField("original_released"));
                const QString released = edition && !edition->released.isEmpty()
                    ? edition->released : browseText(releaseField("released"));
                QString year = extractYear(originalReleased);
                if (year.isEmpty()) year = extractYear(released);
                if (year.isEmpty())
                    groups.push_back({QStringLiteral("core-unknown-year"), QStringLiteral("Unknown year"), {}});
                else
                    groups.push_back({QStringLiteral("core-year/") + year, year, {}});
                break;
            }
            case BrowseGroupMode::Composer: {
                QSet<QString> seen;
                const auto collectComposers = [&](const Value *contributors) {
                    for (const auto &entry : musicdata::items(contributors)) {
                        const QString name = displayText(textMember(entry, "name")).trimmed();
                        if (name.isEmpty()) continue;
                        bool isComposer = false;
                        for (const auto &role : musicdata::items(member(entry, "roles"))) {
                            if (textMember(role, "role") == "composer") {
                                isComposer = true;
                                break;
                            }
                        }
                        if (!isComposer) continue;
                        const QString folded = cachedFold(name);
                        if (folded.isEmpty() || seen.contains(folded)) continue;
                        seen.insert(folded);
                        groups.push_back({QStringLiteral("core-composer/") + folded, name, {}});
                    }
                };
                collectComposers(member(file.workFields, "contributors"));
                collectComposers(member(file.performerFields, "contributors"));
                for (const auto &raw : file.tagComposers) {
                    const QString name = displayText(raw).trimmed();
                    const QString folded = cachedFold(name);
                    if (folded.isEmpty() || seen.contains(folded)) continue;
                    seen.insert(folded);
                    groups.push_back({QStringLiteral("core-composer/") + folded, name, {}});
                }
                if (groups.isEmpty())
                    groups.push_back({QStringLiteral("core-unknown-composer"), QStringLiteral("Unknown composer"), {}});
                break;
            }
            }

            auto &album = result.albums[identity.albumKey];
            if (album.display.browseId.isEmpty()) {
                album.display.browseId = identity.albumKey;
                album.artistKey = identity.artistKey;
                album.display.albumArtistName = credits.label.isEmpty() ? QStringLiteral("Unknown artist") : credits.label;
                album.display.title = edition && !edition->title.isEmpty() ? edition->title : browseText(releaseField("title"));
                if (album.display.title.isEmpty()) album.display.title = QStringLiteral("Unknown release");
                album.display.date = edition && !edition->released.isEmpty() ? edition->released : browseText(releaseField("released"));
                album.display.originalDate = edition && !edition->originalReleased.isEmpty()
                    ? edition->originalReleased : browseText(releaseField("original_released"));
                album.display.representativeDir = dir;
                album.display.browseDetail = edition ? dir + u'\n' + identity.release
                                                     : (scannerObservation ? dir : QStringLiteral("File observation: %1").arg(path));
                album.commonAlbumArtists = identity.albumArtists;
                budget.spend(mapNodeOverhead + sizeof(BrowseAlbum) + textBytes(album.display.browseId)
                    + textBytes(album.artistKey) + textBytes(album.display.albumArtistName)
                    + textBytes(album.display.title) + textBytes(album.display.date) + textBytes(album.display.originalDate)
                    + textBytes(album.display.representativeDir) + textBytes(album.display.browseDetail)
                    + textBytes(album.commonAlbumArtists));
            }
            auto slotId = identity.slot.toUtf8();
            auto evidence = packBrowseEvidence(identity, album, membership ? &membership->source : nullptr);
            budget.spend(textBytes(slotId) + textBytes(slot.title) + textBytes(evidence));
            album.display.addedMtime = std::max(album.display.addedMtime, static_cast<qint64>(file.modified));
            const auto capacity = album.sources.capacity();
            const qsizetype sourceOrdinal = album.sources.size();
            album.sources.push_back({path, fileId, std::move(slotId), file.placementVersion, slot.medium, slot.position,
                std::move(slot.title), std::move(evidence)});
            budget.spend((album.sources.capacity() - capacity) * sizeof(BrowseFile)
                + (capacity == 0 ? allocationOverhead : 0));

            for (const auto &group : groups) {
                auto &artist = result.artists[group.key];
                if (artist.display.browseId.isEmpty()) {
                    artist.display.browseId = group.key;
                    artist.display.name = group.name;
                    artist.display.browseDetail = group.detail;
                    budget.spend(mapNodeOverhead + sizeof(BrowseArtist)
                        + textBytes(artist.display.browseId) + textBytes(artist.display.name) + textBytes(artist.display.browseDetail));
                }
                if (!artist.albums.contains(identity.albumKey)) {
                    artist.albums.insert(identity.albumKey, {});
                    budget.spend(mapNodeOverhead + textBytes(identity.albumKey));
                }
                if (trackFiltered) {
                    pendingFilteredSources[identity.albumKey][group.key].push_back(sourceOrdinal);
                }
            }
        };
        QVarLengthArray<const LocalCatalogueFile::Membership *, 4> slotsById;
        for (const auto &membership : file.memberships) {
            if (membership.source.release) slotsById.push_back(&membership);
        }
        const auto target = [](const auto *membership) -> const std::string & { return membership->source.target; };
        std::ranges::sort(slotsById, {}, target);
        for (auto slot = slotsById.begin(); slot != slotsById.end();) {
            const auto end = std::find_if(std::next(slot), slotsById.end(), [&](const auto *membership) {
                return target(membership) != target(*slot);
            });
            if (end == std::next(slot)) {
                hasEdition = true;
                add(*slot);
            }
            slot = end;
        }
        if (!hasEdition) {
            // Recording-only evidence stays scoped to this file. Competing
            // accepted recordings cannot pick a shared release or recording.
            add(file.memberships.size() == 1 && !file.memberships.front().source.release
                ? &file.memberships.front() : nullptr);
        }
        if (updatePrevObs) {
            prevObsDir = dir;
            prevObsTitle = std::move(nextObsTitle);
            prevObsArtist = std::move(nextObsArtist);
            prevObsAlbumKey = std::move(nextObsAlbumKey);
            prevObsReleaseFields = std::move(file.releaseFields);
            hasPrevObs = true;
        }
    }, cancelled, readOptions));
    if (cancelled()) return {};
    for (auto it = result.albums.begin(); it != result.albums.end(); ++it) {
        if (cancelled()) return {};
        auto &album = it.value();
        const auto count = album.sources.size();
        if (count == 1) {
            album.display.trackCount = 1;
            continue;
        }
        QVector<qsizetype> order(count);
        for (qsizetype i = 0; i < count; ++i) order[i] = i;
        std::ranges::sort(order, [&](qsizetype ia, qsizetype ib) {
            const auto &a = album.sources[ia];
            const auto &b = album.sources[ib];
            const auto placementA = std::tie(a.medium, a.position, a.path, a.file, a.slot);
            const auto placementB = std::tie(b.medium, b.position, b.path, b.file, b.slot);
            if (placementA != placementB) return placementA < placementB;
            return album.identity(a).recording < album.identity(b).recording;
        });
        QVector<BrowseFile> sorted;
        sorted.reserve(count);
        QVector<qsizetype> newPosition(count);
        for (qsizetype pos = 0; pos < count; ++pos) {
            newPosition[order[pos]] = pos;
            sorted.push_back(std::move(album.sources[order[pos]]));
        }
        album.sources = std::move(sorted);
        QSet<QByteArray> slotsSeen;
        for (const auto &source : album.sources)
            slotsSeen.insert(source.slot.isEmpty() ? source.file : source.slot);
        album.display.trackCount = static_cast<int>(slotsSeen.size());

        if (trackFiltered) {
            const auto filteredIt = pendingFilteredSources.constFind(it.key());
            if (filteredIt != pendingFilteredSources.cend()) {
                for (auto groupIt = filteredIt->cbegin(); groupIt != filteredIt->cend(); ++groupIt) {
                    QVector<qsizetype> remapped;
                    remapped.reserve(groupIt.value().size());
                    for (const qsizetype oldOrdinal : groupIt.value()) remapped.push_back(newPosition[oldOrdinal]);
                    std::ranges::sort(remapped);
                    remapped.erase(std::ranges::unique(remapped).begin(), remapped.end());
                    if (remapped.size() < count) {
                        auto &artist = result.artists[groupIt.key()];
                        artist.albums[it.key()] = std::move(remapped);
                    }
                }
            }
        }
    }
    for (auto &artist : result.artists) {
        if (cancelled()) return {};
        artist.display.albumCount = static_cast<int>(artist.albums.size());
    }
    return result;
}

Track projectBrowseFile(const LocalDirectoryFile &file, const BrowseFile &source, const BrowseAlbum &album)
{
    auto projected = projectLocalFile(file, source.path);
    auto &track = projected.first;
    track.localCatalogue = album.identity(source);
    track.albumArtistName = album.display.albumArtistName;
    track.albumTitle = album.display.title;
    if (!album.display.date.isEmpty()) track.date = album.display.date;
    if (!album.display.originalDate.isEmpty()) track.originalDate = album.display.originalDate;
    if (source.position > 0) track.trackNumber = source.position;
    if (source.medium > 0) track.discNumber = source.medium;
    if (!source.title.isEmpty()) track.title = source.title;
    if (track.title.isEmpty()) track.title = track.filename;
    return std::move(projected.first);
}

void applyActiveRating(Track &track, const ActiveRating &rating)
{
    if (rating.state == PersonalState::Unobserved) return;
    track.hasUserRating = rating.state == PersonalState::Set || rating.state == PersonalState::Cleared;
    track.effectiveRating0To100 = rating.score ? static_cast<int>(*rating.score) : Rating::unset;
}

void applyActivePreference(Track &track, const ActivePreference &preference)
{
    if (preference.state == PersonalState::Unobserved) {
        track.hasCorePreference = false;
        track.corePreference.clear();
        return;
    }
    track.hasCorePreference = true;
    if (preference.state == PersonalState::Set && preference.value) {
        track.corePreference = *preference.value == Preference::Like
            ? QStringLiteral("like")
            : QStringLiteral("dislike");
    } else {
        track.corePreference.clear();
    }
}

void applyLocalRating(const CoreStore &core, Track &track, const QString &recording, const std::function<bool()> &cancelled)
{
    if (recording.isEmpty()) return;
    const auto installation = requireRead(core.installation());
    const std::array subjects{recording.toStdString()};
    const auto ratings = requireRead(core.activeRatings(installation.listener, subjects, {}, {{}, cancelled}));
    applyActiveRating(track, ratings.front());
}

} // namespace LocalCatalogue
