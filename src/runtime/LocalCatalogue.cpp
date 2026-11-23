#include "runtime/LocalCatalogue.h"

#include "core/FileRatingObservation.h"

#include "domain/DomainCommands.h"
#include "musicdata/TransformRecords.h"

#include <QDateTime>

#include "db/AsyncStoreWorker.h"
#include "db/Database.h"
#include "db/SqlUtil.h"
#include "musicdata/ReaderRules.h"
#include "scanner/TagReader.h"

#include <QCryptographicHash>
#include <QDataStream>
#include <QFileInfo>
#include <QIODevice>
#include <QSet>
#include <algorithm>
#include <array>
#include <tuple>

namespace LocalCatalogue {
using namespace muzaiten::domain;

namespace {
template<class T>
T requireRead(CoreResult<T> result)
{
    if (!result) throw AsyncStoreRejection(result.error().detail);
    if constexpr (!std::is_void_v<T>) return std::move(*result);
}

} // namespace

PlaylistOccurrenceInput playlistInput(const PlaylistItem &item, bool replaceMatch)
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
        if (replaceMatch) eraseMember(value, "connection");
    }
    if (isNew && !item.sourceText.isEmpty()) setText(value, "text", item.sourceText);

    if (!get<Value::Map>(member(value, "extensions"))) setMember(value, "extensions", object());
    auto &extensions = *editMember(value, "extensions");
    if (!get<Value::Map>(member(extensions, "org.muzaiten"))) setMember(extensions, "org.muzaiten", object());
    auto &details = *editMember(extensions, "org.muzaiten");
    setText(details, "comment", item.comment);
    setText(details, "query", item.query);
    setText(details, "external_id", item.externalId);
    setMember(details, "added_at", Value{static_cast<std::uint64_t>(std::max<qint64>(0, item.addedAt))});
    setMember(details, "modified_at", Value{static_cast<std::uint64_t>(QDateTime::currentSecsSinceEpoch())});
    return {encodeRecord(value)};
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
        throw AsyncStoreRejection(failures.error().toStdString());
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
    track.localFile = LocalFileIdentity{QString::fromUtf8(file.id.data(), file.id.size()), file.placementVersion, file.observed};
    MetadataBlob::FullMetadata tags;
    if (!file.archive.empty()) {
        const auto archive = QByteArray::fromRawData(reinterpret_cast<const char *>(file.archive.data()), file.archive.size());
        constexpr qint64 maxCaptureBytes = 256 * 1024;
        auto captured = MetadataBlob::decodeChecked(archive, file.archiveSize, maxCaptureBytes);
        if (!captured) throw AsyncStoreRejection("Invalid local file capture");
        tags = std::move(*captured);
        TagReader::applyCapturedTags(track, tags);
        if (const auto exact = muzaiten::observeFileRating(tags).value) {
            track.rating0To100 = *exact;
            track.effectiveRating0To100 = *exact;
        }
    }
    return std::make_pair(std::move(track), std::move(tags));
}

namespace {
QString displayText(std::string_view text)
{
    return QString::fromUtf8(text.data(), static_cast<qsizetype>(text.size()));
}

QStringList displayIds(const std::vector<std::string> &ids)
{
    QStringList result;
    for (const auto &id : ids) result.push_back(displayText(id));
    return result;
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

BrowseCredits browseCredits(const Value *value, CoreStore &core, QHash<QString, QString> &aliases)
{
    BrowseCredits result;
    QString join;
    for (const auto &credit : musicdata::items(value)) {
        const auto id = displayText(textMember(credit, "artist"));
        auto name = displayText(textMember(credit, "name"));
        if (id.isEmpty()) continue;
        if (name.isEmpty()) {
            const auto held = requireRead(core.find(id.toStdString()));
            if (held) name = displayText(textMember(musicdata::decodeRecord(held->body), "name"));
        }
        auto canonical = aliases.constFind(id);
        if (canonical == aliases.cend())
            canonical = aliases.insert(id, displayText(requireRead(core.localArtistCanonical(id.toStdString()))));
        result.label += join + name;
        const auto *separator = musicdata::get<std::string>(member(credit, "join"));
        join = separator ? displayText(*separator) : QStringLiteral(" / ");
        result.ids.push_back(id);
        result.canonical.push_back(*canonical);
    }
    return result;
}

struct EditionSummary {
    struct Slot {
        int medium = 0, position = 0;
        QString title;
    };

    QString title, released, originalReleased;
    BrowseCredits credits;
    QHash<QString, Slot> layout;
};

QString browseText(const Value *field)
{
    const auto *text = musicdata::get<std::string>(field);
    return text ? displayText(*text) : QString{};
}

void spendBrowseBytes(qsizetype &remaining, qsizetype bytes)
{
    remaining -= bytes;
    if (remaining < 0) throw AsyncStoreRejection("The local catalogue exceeds the browse memory limit");
}

EditionSummary summarizeEdition(CoreStore &core, std::string_view release, QHash<QString, QString> &aliases,
    qsizetype &budget, const std::function<bool()> &cancelled)
{
    const auto edition = requireRead(core.localEdition(release, {{}, cancelled}));
    EditionSummary summary;
    summary.title = browseText(editionField(edition, "title"));
    summary.released = browseText(editionField(edition, "released"));
    summary.originalReleased = browseText(editionField(edition, "original_released"));
    summary.credits = browseCredits(editionField(edition, "credits"), core, aliases);
    spendBrowseBytes(budget, sizeof(EditionSummary)
        + 2 * (summary.title.size() + summary.credits.label.size() + 96 * summary.credits.ids.size()));
    for (const auto &medium : musicdata::items(member(edition.layout, "media"))) {
        for (const auto &track : musicdata::items(member(medium, "tracks"))) {
            const auto id = displayText(textMember(track, "id"));
            const auto title = displayText(textMember(track, "title"));
            spendBrowseBytes(budget, sizeof(EditionSummary::Slot) + 2 * (id.size() + title.size()));
            summary.layout.insert(id, {slotPosition(medium), slotPosition(track), title});
        }
    }
    return summary;
}

} // namespace

BrowseIndex makeBrowseIndex(CoreStore &core, LocalCatalogueRevision revision,
    std::optional<std::vector<std::string>> roots, bool showPlaceholders, const std::function<bool()> &cancelled)
{
    BrowseIndex result{std::move(revision), std::move(roots), showPlaceholders, {}};
    QHash<QString, QString> aliases;
    QHash<QString, EditionSummary> editions;
    qsizetype budget = 128 * 1024 * 1024;
    requireRead(core.visitLocalCatalogue(result.roots, [&](LocalCatalogueFile file) {
        if (!showPlaceholders && file.observedRecording.empty()) return;
        const auto path = representablePath(file.path);
        if (path.isEmpty()) return;
        const auto fileId = displayText(file.file);
        const auto dir = QFileInfo(path).absolutePath();
        bool hasEdition = false;
        const auto add = [&](const LocalCatalogueFile::Membership *membership) {
            LocalCatalogueIdentity identity;
            identity.observedRecording = displayText(file.observedRecording);
            identity.recording = displayText(membership ? membership->recording : file.observedRecording);
            const EditionSummary *edition = nullptr;
            EditionSummary::Slot slot;
            if (membership) {
                const auto &source = membership->source;
                identity.canonicalRecording = displayText(membership->canonicalRecording);
                identity.sourceLinks = displayIds(source.links);
                identity.playLinks = displayIds(source.playsRecording);
                if (source.release) {
                    identity.release = displayText(*source.release);
                    identity.slot = displayText(source.target);
                    auto held = editions.constFind(identity.release);
                    if (held == editions.cend())
                        held = editions.insert(identity.release, summarizeEdition(core, *source.release, aliases, budget, cancelled));
                    edition = &*held;
                    slot = edition->layout.value(identity.slot);
                }
            }
            const auto observedRelease = displayText(file.observedRelease);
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
            identity.artistKey = credits.canonical.isEmpty()
                ? QStringLiteral("core-file-artist/") + fileId
                : QStringLiteral("core-artist/") + credits.canonical.join(u'/');
            identity.albumKey = edition ? identity.release : QStringLiteral("core-file-album/") + fileId;
            const auto observedTitle = browseText(releaseField("title"));
            const auto label = credits.label.simplified().normalized(QString::NormalizationForm_C).toCaseFolded();
            const bool provisional = file.scannerEdition && sameObservation && !observedTitle.isEmpty()
                && !label.isEmpty() && !credits.ids.isEmpty();
            if (provisional) {
                if (credits.ids == credits.canonical)
                    identity.artistKey = QStringLiteral("core-obs-artist/") + label;
                QByteArray coordinates;
                QDataStream key(&coordinates, QIODevice::WriteOnly);
                key << dir << observedTitle << label;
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
            spendBrowseBytes(budget, sizeof(BrowseFile) + sizeof(BrowseAlbum) + sizeof(BrowseArtist)
                + 2 * (path.size() + identity.artistKey.size() + identity.albumKey.size() + credits.label.size()
                    + (identity.sourceLinks.size() + identity.playLinks.size()) * 48));

            auto &artist = result.artists[identity.artistKey];
            if (artist.display.browseId.isEmpty()) {
                artist.display.browseId = identity.artistKey;
                artist.display.name = credits.label.isEmpty() ? QStringLiteral("Unknown artist") : credits.label;
                artist.display.browseDetail = dir;
                if (!credits.ids.isEmpty()) artist.display.browseDetail += u'\n' + credits.ids.join(QStringLiteral(", "));
            }
            auto &album = artist.albums[identity.albumKey];
            if (album.display.browseId.isEmpty()) {
                album.display.browseId = identity.albumKey;
                album.display.albumArtistName = artist.display.name;
                album.display.title = edition && !edition->title.isEmpty() ? edition->title : browseText(releaseField("title"));
                if (album.display.title.isEmpty()) album.display.title = QStringLiteral("Unknown release");
                album.display.date = edition && !edition->released.isEmpty() ? edition->released : browseText(releaseField("released"));
                album.display.originalDate = edition && !edition->originalReleased.isEmpty()
                    ? edition->originalReleased : browseText(releaseField("original_released"));
                album.display.representativeDir = dir;
                album.display.browseDetail = edition ? dir + u'\n' + identity.release
                                                     : QStringLiteral("File observation: %1").arg(path);
            }
            album.display.addedMtime = std::max(album.display.addedMtime, static_cast<qint64>(file.modified));
            album.sources.push_back({path, fileId, file.placementVersion, slot.medium, slot.position, std::move(slot.title), std::move(identity)});
        };
        QHash<QString, const LocalCatalogueFile::Membership *> slotsById;
        for (const auto &membership : file.memberships) {
            if (!membership.source.release) continue;
            const auto slot = displayText(membership.source.target);
            const auto entry = slotsById.find(slot);
            if (entry == slotsById.end()) slotsById.insert(slot, &membership);
            else entry.value() = nullptr;
        }
        for (const auto *membership : slotsById) {
            if (!membership) continue;
            hasEdition = true;
            add(membership);
        }
        if (!hasEdition) {
            // Recording-only evidence stays scoped to this file. Competing
            // accepted recordings cannot pick a shared release or recording.
            add(file.memberships.size() == 1 && !file.memberships.front().source.release
                ? &file.memberships.front() : nullptr);
        }
    }, cancelled));
    for (auto &artist : result.artists) {
        if (cancelled()) return {};
        artist.display.albumCount = static_cast<int>(artist.albums.size());
        for (auto &album : artist.albums) {
            QSet<QString> slotsSeen;
            std::ranges::sort(album.sources, [](const BrowseFile &a, const BrowseFile &b) {
                return std::tie(a.medium, a.position, a.path, a.file, a.identity.slot, a.identity.recording)
                    < std::tie(b.medium, b.position, b.path, b.file, b.identity.slot, b.identity.recording);
            });
            for (const auto &source : album.sources)
                slotsSeen.insert(source.identity.slot.isEmpty() ? source.file : source.identity.slot);
            album.display.trackCount = static_cast<int>(slotsSeen.size());
        }
    }
    return result;
}

Track projectBrowseFile(const LocalDirectoryFile &file, const BrowseFile &source, const Album &album)
{
    auto projected = projectLocalFile(file, source.path);
    auto &track = projected.first;
    track.localCatalogue = source.identity;
    track.albumArtistName = album.albumArtistName;
    track.albumTitle = album.title;
    if (!album.date.isEmpty()) track.date = album.date;
    if (!album.originalDate.isEmpty()) track.originalDate = album.originalDate;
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
