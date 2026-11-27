#include "runtime/LocalCatalogue.h"

#include "core/FileRatingObservation.h"

#include "domain/DomainCommands.h"
#include "musicdata/TransformRecords.h"

#include <QDateTime>

#include "db/AsyncStoreWorker.h"
#include "db/Database.h"
#include "db/SqlUtil.h"
#include "musicdata/ReaderRules.h"
#include "runtime/CoreErrorClassify.h"
#include "scanner/TagRating.h"
#include "scanner/TagReader.h"

#include <QCache>
#include <QCryptographicHash>
#include <QDataStream>
#include <QFileInfo>
#include <QIODevice>
#include <QSet>
#include <QVarLengthArray>
#include <algorithm>
#include <array>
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
    meta.modifiedAt = QDateTime::currentSecsSinceEpoch();
    meta.clearCandidates = replaceMatch;

    return {
        encodeRecord(value),
        item.comment.toStdString(),
        std::move(meta),
    };
}

QString representablePath(std::string_view native)
{
    const QByteArrayView bytes(native.data(), static_cast<qsizetype>(native.size()));
    const auto path = QFile::decodeName(bytes.toByteArray());
    return QFile::encodeName(path) == bytes ? path : QString{};
}

std::optional<std::vector<std::string>> configuredLocalRoots(const Database &library, const QString &directory)
{
    SqlUtil::ErrorCapture failures;
    const auto configured = library.localExplorerScope(directory);
    if (!failures.error().isEmpty())
        throw AsyncStoreRejection(Async::classifyStorageMessage(failures.error(), QStringLiteral("local_roots")));
    if (!configured) return std::nullopt;

    std::vector<std::string> enabled;
    enabled.reserve(configured->size());
    for (const auto &root : *configured) enabled.push_back(QFile::encodeName(root).toStdString());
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
    const QFileInfo info(path);
    Track track;
    track.path = path;
    track.filename = info.fileName();
    track.parentDir = info.absolutePath();
    track.fileSize = file.signature.size;
    track.fileMtime = file.signature.mtimeSeconds;
    track.codec = info.suffix().toLower();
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
    if (const auto exact = muzaiten::observeFileRating(*captured).value)
        return *exact;
    TagLib::PropertyMap properties;
    for (auto it = captured->tags.cbegin(); it != captured->tags.cend(); ++it) {
        if (it.key().compare(QLatin1String("RATING"), Qt::CaseInsensitive) != 0
            && it.key().compare(QLatin1String("FMPS_RATING"), Qt::CaseInsensitive) != 0) {
            continue;
        }
        TagLib::StringList values;
        for (const auto &value : it.value())
            values.append(TagLib::String(value.toStdString(), TagLib::String::UTF8));
        properties.insert(TagLib::String(it.key().toStdString(), TagLib::String::UTF8), values);
    }
    return readRating(properties).rating0To100;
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

struct BrowseCredits {
    QString label;
    QStringList ids;
    QStringList canonical;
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
    QCache<QString, QString> fallback;

    ArtistAliasLookup(CoreStore &core, qsizetype budget, const std::function<bool()> &cancelled)
        : preloaded(requireRead(core.localArtistAliases(static_cast<std::size_t>(budget), cancelled))),
          fallback(preloaded.complete ? 0 : budget) {}

    QString canonical(std::string_view nativeId, const QString &id, CoreStore &core)
    {
        if (preloaded.complete && nativeId.starts_with("artist_")) {
            const auto found = preloaded.canonical.find(nativeId);
            return found == preloaded.canonical.end() ? id : displayText(found->second);
        }
        if (const auto *cached = fallback.object(id)) return *cached;
        auto resolved = displayText(requireRead(core.localArtistCanonical(nativeId)));
        if (resolved == id) resolved = id;
        const auto cost = mapNodeOverhead + sizeof(QString) + textBytes(id) + textBytes(resolved);
        fallback.insert(id, new QString(resolved), cost);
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
        result.ids.push_back(canonical == id ? canonical : id);
        result.canonical.push_back(std::move(canonical));
        result.label += join + name;
        const auto *separator = musicdata::get<std::string>(member(credit, "join"));
        join = separator ? displayText(*separator) : QStringLiteral(" / ");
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

EditionSummary summarizeLayoutOnly(const Value &layout, CoreStore &core, ArtistAliasLookup &aliases,
    const std::function<bool()> &cancelled)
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
        for (const auto &track : musicdata::items(member(medium, "tracks"))) {
            if (cancelled()) return {};
            summary.layout.push_back({displayText(textMember(track, "id")), slotPosition(medium), slotPosition(track),
                displayText(textMember(track, "title"))});
        }
    }
    std::ranges::sort(summary.layout, {}, &EditionSummary::Slot::id);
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
        + edition.layout.capacity() * sizeof(EditionSummary::Slot);
    for (const auto &slot : edition.layout)
        bytes += textBytes(slot.id) + textBytes(slot.title);
    return bytes;
}

// Artist and album coordinates are shared. Reconstruct the UTF-16 identity
// for sources selected by a track or search read.
enum EvidenceField : quint8 {
    AlbumRelease = 1,
    CommonAlbumArtists = 2,
    ObservedRecording = 4,
    OriginalRecording = 8
};

QList<QByteArray> utf8Ids(const QStringList &ids)
{
    QList<QByteArray> bytes;
    bytes.reserve(ids.size());
    for (const auto &id : ids) bytes.push_back(id.toUtf8());
    return bytes;
}

QList<QByteArray> utf8Ids(const std::vector<std::string> &ids)
{
    QList<QByteArray> bytes;
    bytes.reserve(static_cast<qsizetype>(ids.size()));
    for (const auto &id : ids) bytes.push_back(QByteArray::fromStdString(id));
    return bytes;
}

QByteArray packBrowseEvidence(const LocalCatalogueIdentity &identity, const BrowseAlbum &album, const SourceBinding *binding)
{
    quint8 shared = 0;
    if (identity.release == album.display.browseId) shared |= AlbumRelease;
    if (identity.albumArtists == album.commonAlbumArtists) shared |= CommonAlbumArtists;
    if (identity.recording == identity.observedRecording) shared |= ObservedRecording;
    if (identity.canonicalRecording == identity.recording) shared |= OriginalRecording;
    QByteArray result;
    QDataStream out(&result, QIODevice::WriteOnly);
    out << shared << identity.observedRecording.toUtf8();
    if (!(shared & AlbumRelease)) out << identity.release.toUtf8();
    if (!(shared & CommonAlbumArtists)) out << utf8Ids(identity.albumArtists);
    if (!(shared & ObservedRecording)) out << identity.recording.toUtf8();
    if (!(shared & OriginalRecording)) out << identity.canonicalRecording.toUtf8();
    if (binding) out << utf8Ids(binding->links) << utf8Ids(binding->playsRecording);
    else out << QList<QByteArray>{} << QList<QByteArray>{};
    result.squeeze();
    return result;
}

QString readId(QDataStream &stream)
{
    QByteArray id;
    stream >> id;
    return QString::fromUtf8(id);
}

QStringList readIds(QDataStream &stream)
{
    QList<QByteArray> ids;
    stream >> ids;
    QStringList result;
    result.reserve(ids.size());
    for (const auto &id : ids) result.push_back(QString::fromUtf8(id));
    return result;
}

} // namespace

LocalCatalogueIdentity BrowseAlbum::identity(const BrowseFile &source) const
{
    QDataStream in(source.evidence);
    quint8 shared = 0;
    in >> shared;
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
    QDataStream in(source.evidence);
    quint8 shared = 0;
    QByteArray observed;
    in >> shared >> observed;
    if (shared & ObservedRecording) return observed.toStdString();
    if (!(shared & AlbumRelease)) {
        QByteArray skipped;
        in >> skipped;
    }
    if (!(shared & CommonAlbumArtists)) {
        QList<QByteArray> skipped;
        in >> skipped;
    }
    QByteArray recording;
    in >> recording;
    return recording.toStdString();
}

BrowseIndex makeBrowseIndex(CoreStore &core, LocalCatalogueRevision revision,
    std::optional<std::vector<std::string>> roots, bool showPlaceholders, const std::function<bool()> &cancelled,
    qsizetype browseBudgetBytes)
{
    BrowseIndex result{std::move(revision), std::move(roots), showPlaceholders, {}};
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
    QCache<QString, EditionSummary> editions(std::max<qsizetype>(1, editionCacheBytes));
    BrowseBudget budget{totalBudget, creditCacheBytes + editionCacheBytes, indexLimit, 0};
    requireRead(core.visitLocalCatalogue(result.roots, [&](LocalCatalogueFile file) {
        if (!showPlaceholders && file.observedRecording.empty()) return;
        const auto path = representablePath(file.path);
        if (path.isEmpty()) return;
        const auto fileId = QByteArray::fromStdString(file.file);
        const auto observedRecording = displayText(file.observedRecording);
        const auto observedRelease = displayText(file.observedRelease);
        const auto dir = QFileInfo(path).absolutePath();
        budget.spend(textBytes(path) + textBytes(fileId));
        bool hasEdition = false;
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
                            openedEdition.emplace(summarizeLayoutOnly(file.observedReleaseLayout, core, aliases, cancelled));
                        } else {
                            openedEdition.emplace(summarizeEdition(core, *source.release, aliases, cancelled));
                        }
                        if (cancelled()) return;
                        edition = &*openedEdition;
                        if (reusable) {
                            const auto cost = editionBytes(identity.release, *edition);
                            if (cost <= editions.maxCost()) {
                                auto *held = new EditionSummary(std::move(*openedEdition));
                                editions.insert(identity.release, held, cost);
                                edition = held;
                            }
                        }
                    }
                    const auto heldSlot = std::ranges::lower_bound(edition->layout, identity.slot, {}, &EditionSummary::Slot::id);
                    if (heldSlot != edition->layout.cend() && heldSlot->id == identity.slot) slot = *heldSlot;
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
            const auto artistLabel = credits.label.simplified().normalized(QString::NormalizationForm_C).toCaseFolded();
            const bool scannerObservation = sameObservation && (!edition || file.scannerEdition);
            identity.artistKey = credits.canonical.isEmpty()
                ? QStringLiteral("core-unknown-artist")
                : QStringLiteral("core-artist/") + credits.canonical.join(u'/');
            identity.albumKey = edition ? identity.release : QStringLiteral("core-file-album/") + QString::fromUtf8(fileId);
            const auto observedTitle = browseText(releaseField("title"));
            if (scannerObservation) {
                if (!artistLabel.isEmpty() && credits.ids == credits.canonical)
                    identity.artistKey = QStringLiteral("core-obs-artist/") + artistLabel;
                QByteArray coordinates;
                QDataStream key(&coordinates, QIODevice::WriteOnly);
                key << dir << observedTitle << artistLabel;
                for (const auto *field : {"released", "original_released", "identifiers", "catalogue_numbers", "country", "labels"}) {
                    if (const auto *value = releaseField(field)) {
                        const auto encoded = musicdata::encodeRecord(*value);
                        key << QByteArray(reinterpret_cast<const char *>(encoded.data()), encoded.size());
                    } else {
                        key << QByteArray();
                    }
                }
                identity.albumKey = QStringLiteral("core-obs-album/")
                    + QString::fromLatin1(QCryptographicHash::hash(coordinates, QCryptographicHash::Sha256).toHex());
            }
            auto &artist = result.artists[identity.artistKey];
            if (artist.display.browseId.isEmpty()) {
                artist.display.browseId = identity.artistKey;
                artist.display.name = credits.label.isEmpty() ? QStringLiteral("Unknown artist") : credits.label;
                if (!credits.canonical.isEmpty()) {
                    artist.display.browseDetail = dir;
                    if (!credits.ids.isEmpty()) artist.display.browseDetail += u'\n' + credits.ids.join(QStringLiteral(", "));
                }
                budget.spend(mapNodeOverhead + sizeof(BrowseArtist)
                    + textBytes(artist.display.browseId) + textBytes(artist.display.name) + textBytes(artist.display.browseDetail));
            }
            auto &album = artist.albums[identity.albumKey];
            if (album.display.browseId.isEmpty()) {
                album.display.browseId = identity.albumKey;
                album.artistKey = artist.display.browseId;
                album.display.albumArtistName = artist.display.name;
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
                    + textBytes(album.display.title) + textBytes(album.display.date) + textBytes(album.display.originalDate)
                    + textBytes(album.display.representativeDir) + textBytes(album.display.browseDetail)
                    + textBytes(album.commonAlbumArtists));
            }
            auto slotId = identity.slot.toUtf8();
            auto evidence = packBrowseEvidence(identity, album, membership ? &membership->source : nullptr);
            budget.spend(textBytes(slotId) + textBytes(slot.title) + textBytes(evidence));
            album.display.addedMtime = std::max(album.display.addedMtime, static_cast<qint64>(file.modified));
            const auto capacity = album.sources.capacity();
            album.sources.push_back({path, fileId, std::move(slotId), file.placementVersion, slot.medium, slot.position,
                std::move(slot.title), std::move(evidence)});
            budget.spend((album.sources.capacity() - capacity) * sizeof(BrowseFile)
                + (capacity == 0 ? allocationOverhead : 0));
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
    }, cancelled));
    if (cancelled()) return {};
    for (auto &artist : result.artists) {
        if (cancelled()) return {};
        artist.display.albumCount = static_cast<int>(artist.albums.size());
        for (auto &album : artist.albums) {
            if (cancelled()) return {};
            if (album.sources.size() == 1) {
                album.display.trackCount = 1;
                continue;
            }
            QSet<QByteArray> slotsSeen;
            std::ranges::sort(album.sources, [&](const BrowseFile &a, const BrowseFile &b) {
                const auto placementA = std::tie(a.medium, a.position, a.path, a.file, a.slot);
                const auto placementB = std::tie(b.medium, b.position, b.path, b.file, b.slot);
                if (placementA != placementB) return placementA < placementB;
                return album.identity(a).recording < album.identity(b).recording;
            });
            for (const auto &source : album.sources)
                slotsSeen.insert(source.slot.isEmpty() ? source.file : source.slot);
            album.display.trackCount = static_cast<int>(slotsSeen.size());
        }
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

void applyLocalRating(const CoreStore &core, Track &track, const QString &recording, const std::function<bool()> &cancelled)
{
    if (recording.isEmpty()) return;
    const auto installation = requireRead(core.installation());
    const std::array subjects{recording.toStdString()};
    const auto ratings = requireRead(core.personalViews(installation.listener, subjects, {}, {{}, cancelled}));
    const auto &rating = ratings.front().active;
    if (rating.state == PersonalState::Unobserved) return;
    track.hasUserRating = rating.state == PersonalState::Set || rating.state == PersonalState::Cleared;
    track.effectiveRating0To100 = rating.score ? static_cast<int>(*rating.score) : Rating::unset;
}

} // namespace LocalCatalogue
