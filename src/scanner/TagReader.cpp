#include "scanner/TagReader.h"

#include <linux/openat2.h>
#include <sys/syscall.h>
#include "core/MediaRef.h"
#include "core/ScanReadWitness.h"

#include "core/Rating.h"
#include "domain/RatingPublicationProof.h"
#include "scanner/TagRating.h"
#include "scanner/FileRatingContainer.h"

#include <QFile>
#include <QFileInfo>
#include <QStringList>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

#include <taglib/audioproperties.h>
#include <taglib/fileref.h>
#include <taglib/tfilestream.h>
#include <taglib/tpropertymap.h>
#include <taglib/tstring.h>
#include <taglib/tstringlist.h>

// Per-format property subclasses that expose bitsPerSample(). The base
// AudioProperties does not, so bit depth requires a downcast (see readBitsPerSample).
#include <taglib/aiffproperties.h>
#include <taglib/apeproperties.h>
#include <taglib/dsdiffproperties.h>
#include <taglib/dsfproperties.h>
#include <taglib/flacproperties.h>
#include <taglib/mp4properties.h>
#include <taglib/opusproperties.h>
#include <taglib/speexproperties.h>
#include <taglib/trueaudioproperties.h>
#include <taglib/vorbisproperties.h>
#include <taglib/wavpackproperties.h>
#include <taglib/wavproperties.h>

namespace {

QString toQString(const TagLib::String &value)
{
    return QString::fromStdString(value.to8Bit(true));
}

QString firstProperty(const TagLib::PropertyMap &properties, const QStringList &keys)
{
    for (const QString &key : keys) {
        const TagLib::String tagKey(key.toStdString(), TagLib::String::UTF8);
        const auto values = properties[tagKey];
        if (!values.isEmpty()) {
            const QString value = toQString(values.front()).trimmed();
            if (!value.isEmpty()) {
                return value;
            }
        }
    }
    return {};
}

int firstIntProperty(const TagLib::PropertyMap &properties, const QStringList &keys)
{
    const QString value = firstProperty(properties, keys);
    bool ok = false;
    const int parsed = value.toInt(&ok);
    return ok ? parsed : 0;
}

int firstTrackPart(const TagLib::PropertyMap &properties, const QStringList &keys)
{
    const QString value = firstProperty(properties, keys);
    const QString first = value.section(QLatin1Char('/'), 0, 0);
    bool ok = false;
    const int parsed = first.toInt(&ok);
    return ok ? parsed : 0;
}

void applyProperties(Track &track, const TagLib::PropertyMap &properties)
{
    track.albumArtistName = firstProperty(properties, {
        QStringLiteral("ALBUMARTIST"),
        QStringLiteral("ALBUM ARTIST"),
        QStringLiteral("ALBUM_ARTIST"),
    });
    if (track.albumArtistName.isEmpty()) {
        track.albumArtistName = track.artistName;
    }

    // Sort/reading names (often romaji/kana for non-Latin titles via MusicBrainz).
    // Combine the standard *SORT tag with the Classical Extras "*SORTEN" variant
    // (a latin/romaji transliteration) when present — both feed search recall.
    const auto sortName = [&](const QString &key) {
        const QString primary = firstProperty(properties, {key});
        const QString latin = firstProperty(properties, {key + QStringLiteral("EN")});
        if (latin.isEmpty() || latin == primary) {
            return primary;
        }
        return primary.isEmpty() ? latin : primary + QLatin1Char(' ') + latin;
    };
    track.titleSort       = sortName(QStringLiteral("TITLESORT"));
    track.artistSort      = sortName(QStringLiteral("ARTISTSORT"));
    track.albumArtistSort = sortName(QStringLiteral("ALBUMARTISTSORT"));
    track.albumSort       = sortName(QStringLiteral("ALBUMSORT"));

    const TagRatingReadResult rating = readRating(properties);
    if (rating.rating0To100 >= 0) {
        track.rating0To100 = rating.rating0To100;
        track.ratingSource = rating.source;
    }

    track.trackNumber = track.trackNumber == 0 ? firstTrackPart(properties, {QStringLiteral("TRACKNUMBER"), QStringLiteral("TRACK")}) : track.trackNumber;
    track.trackTotal = firstIntProperty(properties, {QStringLiteral("TRACKTOTAL"), QStringLiteral("TOTALTRACKS")});
    track.discNumber = firstTrackPart(properties, {QStringLiteral("DISCNUMBER"), QStringLiteral("DISC")});
    track.discTotal = firstIntProperty(properties, {QStringLiteral("DISCTOTAL"), QStringLiteral("TOTALDISCS")});
    track.originalDate = firstProperty(properties, {QStringLiteral("ORIGINALDATE"), QStringLiteral("ORIGINALYEAR")});

    track.musicBrainz.artistId = firstProperty(properties, {QStringLiteral("MUSICBRAINZ_ARTISTID")});
    track.musicBrainz.albumArtistId = firstProperty(properties, {QStringLiteral("MUSICBRAINZ_ALBUMARTISTID")});
    track.musicBrainz.releaseId = firstProperty(properties, {QStringLiteral("MUSICBRAINZ_ALBUMID"), QStringLiteral("MUSICBRAINZ_RELEASEID")});
    track.musicBrainz.releaseGroupId = firstProperty(properties, {QStringLiteral("MUSICBRAINZ_RELEASEGROUPID")});
    track.musicBrainz.recordingId = firstProperty(properties, {QStringLiteral("MUSICBRAINZ_TRACKID"), QStringLiteral("MUSICBRAINZ_RECORDINGID")});
    track.musicBrainz.trackId = firstProperty(properties, {QStringLiteral("MUSICBRAINZ_RELEASETRACKID")});
    track.musicBrainz.workId = firstProperty(properties, {QStringLiteral("MUSICBRAINZ_WORKID")});

    if (track.title.isEmpty()) {
        track.title = QFileInfo(track.filename).completeBaseName();
    }
    if (track.albumTitle.isEmpty()) {
        track.albumTitle = QStringLiteral("[unknown album]");
    }
    if (track.artistName.isEmpty()) {
        track.artistName = QStringLiteral("[unknown artist]");
    }
    if (track.albumArtistName.isEmpty()) {
        track.albumArtistName = track.artistName;
    }
}

// The real codec, where the extension does not already name it. An Ogg file
// may carry Vorbis, FLAC, Opus or Speex and an MP4 file may carry AAC or ALAC,
// so `.oga` and `.m4a` say nothing about what is inside. TagLib has already
// identified the stream, so asking costs nothing.
//
// Formats whose extension is the codec fall through to the suffix. DSDIFF is
// reported as `dff` for both of its extensions, because DSD detection tests the
// codec and `.dsdiff` would otherwise not be recognized as DSD at all.
QString readCodec(const TagLib::AudioProperties *audio, const QString &suffix)
{
    if (audio == nullptr) {
        return suffix;
    }
    if (dynamic_cast<const TagLib::Vorbis::Properties *>(audio) != nullptr) {
        return QStringLiteral("vorbis");
    }
    if (dynamic_cast<const TagLib::Ogg::Opus::Properties *>(audio) != nullptr) {
        return QStringLiteral("opus");
    }
    if (dynamic_cast<const TagLib::Ogg::Speex::Properties *>(audio) != nullptr) {
        return QStringLiteral("speex");
    }
    if (dynamic_cast<const TagLib::FLAC::Properties *>(audio) != nullptr) {
        return QStringLiteral("flac");
    }
    if (const auto *p = dynamic_cast<const TagLib::MP4::Properties *>(audio)) {
        switch (p->codec()) {
        case TagLib::MP4::Properties::ALAC:
            return QStringLiteral("alac");
        case TagLib::MP4::Properties::AAC:
            return QStringLiteral("aac");
        default:
            return suffix;
        }
    }
    if (dynamic_cast<const TagLib::DSDIFF::Properties *>(audio) != nullptr) {
        return QStringLiteral("dff");
    }
    return suffix;
}

// Bit depth lives on per-format AudioProperties subclasses, not the base class.
// Probe the lossless formats that expose bitsPerSample(); lossy formats
// (MP3/Vorbis/Opus/Speex/Musepack) have no fixed sample depth and return 0.
int readBitsPerSample(const TagLib::AudioProperties *audio)
{
    if (audio == nullptr) {
        return 0;
    }
    if (const auto *p = dynamic_cast<const TagLib::FLAC::Properties *>(audio)) {
        return p->bitsPerSample();
    }
    if (const auto *p = dynamic_cast<const TagLib::RIFF::WAV::Properties *>(audio)) {
        return p->bitsPerSample();
    }
    if (const auto *p = dynamic_cast<const TagLib::RIFF::AIFF::Properties *>(audio)) {
        return p->bitsPerSample();
    }
    if (const auto *p = dynamic_cast<const TagLib::APE::Properties *>(audio)) {
        return p->bitsPerSample();
    }
    if (const auto *p = dynamic_cast<const TagLib::WavPack::Properties *>(audio)) {
        return p->bitsPerSample();
    }
    if (const auto *p = dynamic_cast<const TagLib::MP4::Properties *>(audio)) {
        return p->bitsPerSample();
    }
    if (const auto *p = dynamic_cast<const TagLib::DSF::Properties *>(audio)) {
        return p->bitsPerSample();
    }
    if (const auto *p = dynamic_cast<const TagLib::DSDIFF::Properties *>(audio)) {
        return p->bitsPerSample();
    }
    if (const auto *p = dynamic_cast<const TagLib::TrueAudio::Properties *>(audio)) {
        return p->bitsPerSample();
    }
    return 0;
}

// Per-thread path of the read in progress, so the TagLib debug listener can
// attribute warnings (which fire synchronously on this thread) to the file.
thread_local QString g_currentScanFile;

struct ActiveScanFile {
    explicit ActiveScanFile(const QString &path) { g_currentScanFile = path; }
    ~ActiveScanFile() { g_currentScanFile.clear(); }
};

} // namespace

QString TagReader::currentScanFile()
{
    return g_currentScanFile;
}

Track TagReader::read(const QString &path, MetadataBlob::FullMetadata *fullMetadata) const
{
    if (isExtensionMedia(path)) {
        Track track;
        track.path = path;
        track.scanError = QStringLiteral("Extension media has no local file tags");
        return track;
    }
    const ActiveScanFile active(path);
    const QByteArray localPath = path.toUtf8();
    TagLib::FileStream stream(localPath.constData(), /*openReadOnly=*/true);
    return readStream(path, stream, fullMetadata);
}

std::optional<ScanReadWitness> TagReader::readObserved(const std::string &nativePath,
    const ScanFileSignature &expected, Track &track, MetadataBlob::FullMetadata &metadata,
    bool rejectSymlinkAncestors, bool *inconclusive) const
{
    if (inconclusive) *inconclusive = false;
    const QByteArray native(nativePath.data(), static_cast<qsizetype>(nativePath.size()));
    const auto path = QString::fromUtf8(native);
    if (path.toUtf8() != native || isExtensionMedia(path)) return {};
    const auto selected = scanPathWitness(nativePath);
    if (!selected || selected->signature != expected) return {};
    constexpr auto flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
    const open_how how{flags, 0, RESOLVE_NO_SYMLINKS};
    const int fd = rejectSymlinkAncestors
        ? static_cast<int>(syscall(SYS_openat2, AT_FDCWD, native.constData(), &how, sizeof how))
        : open(native.constData(), flags);
    if (fd < 0) {
        if (inconclusive && (errno == EIO || errno == ESTALE || errno == ENOMEM
                || errno == EMFILE || errno == ENFILE || errno == EAGAIN))
            *inconclusive = true;
        return {};
    }
    struct Close {
        int fd;
        ~Close() { close(fd); }
    } closeFile{fd};
    const auto statOpened = [fd]() {
        struct stat info {};
        return fstat(fd, &info) == 0 ? scanReadWitness(info) : std::nullopt;
    };
    const auto before = statOpened();
    if (!before) {
        if (inconclusive && (errno == EIO || errno == ESTALE || errno == ENOMEM))
            *inconclusive = true;
        return {};
    }
    if (before != selected) return {};

    // TagLib selects a parser from the original name, while the stream opens
    // the pinned descriptor. Neither rename nor replacement redirects it.
    class NamedStream final : public TagLib::FileStream {
    public:
        NamedStream(const QByteArray &descriptorPath, const QByteArray &name)
            : TagLib::FileStream(descriptorPath.constData(), true), nativeName(name) {}
        TagLib::FileName name() const override { return nativeName.constData(); }
    private:
        const QByteArray &nativeName;
    };
    {
        const ActiveScanFile active(path);
        NamedStream stream(QByteArrayLiteral("/proc/self/fd/") + QByteArray::number(fd), native);
        metadata = {};
        track = readStream(path, stream, &metadata, &before->signature);
    }
    if (!track.scanError.isEmpty()) return {};
    using ProbeResult = muzaiten::domain::RatingPublicationProof::AudioFrameProbeResult;
    const auto probe = muzaiten::domain::RatingPublicationProof::probeDecodableAudioFrame(
        fd, QFileInfo(path).fileName().toUtf8().constData());
    if (probe != ProbeResult::Decodable) {
        if (probe == ProbeResult::Inconclusive) {
            if (inconclusive) *inconclusive = true;
            track.scanError = QStringLiteral("Audio frame probe inconclusive");
        } else {
            track.scanError = QStringLiteral("No decodable audio frames");
        }
        return {};
    }

    using muzaiten::scanner::detail::readRatingContainer;
    QFile media;
    if (media.open(fd, QIODevice::ReadOnly, QFileDevice::DontCloseHandle)) {
        if (const auto header = readRatingContainer(media, QFileInfo(path).suffix().toLower(), false)) {
            const auto compatible = [&](const QString &key, const std::optional<QStringList> &raw) {
                const auto mapped = metadata.tags.value(key);
                if (!raw) return mapped.empty();
                auto cursor = raw->cbegin();
                for (const auto &value : mapped) {
                    cursor = std::find(cursor, raw->cend(), value);
                    if (cursor == raw->cend()) return false;
                    ++cursor;
                }
                return true;
            };
            const auto ratingKey = QStringLiteral("RATING"), fmpsKey = QStringLiteral("FMPS_RATING");
            if (compatible(ratingKey, header->fields.rating) && compatible(fmpsKey, header->fields.fmps)) {
                const auto set = [&](const QString &key, const std::optional<QStringList> &values) {
                    if (values) metadata.tags.insert(key, *values);
                    else metadata.tags.remove(key);
                };
                set(ratingKey, header->fields.rating);
                set(fmpsKey, header->fields.fmps);
                metadata.rawRatingFields = true;
                if (header->ogg) {
                    metadata.ratingStream = header->ogg->serial;
                    metadata.ratingWholeStreamFile = muzaiten::scanner::detail::coversOggFile(media, *header->ogg);
                }
            }
        }
    }
    if (statOpened() != before || scanPathWitness(nativePath) != before) return {};
    return before;
}

Track TagReader::readStream(const QString &path, TagLib::IOStream &stream, MetadataBlob::FullMetadata *fullMetadata,
    const ScanFileSignature *signature) const
{
    QFileInfo info(path);

    Track track;
    track.path = info.absoluteFilePath();
    track.parentDir = info.absolutePath();
    track.filename = info.fileName();
    track.fileSize = signature ? signature->size : info.size();
    track.fileMtime = signature ? signature->mtimeSeconds : info.lastModified().toSecsSinceEpoch();
    TagLib::FileRef file(&stream, /*readAudioProperties=*/true);
    if (file.isNull()) {
        track.scanError = QStringLiteral("TagLib could not open file");
        return track;
    }

    const QString suffix = info.suffix().toLower();
    const TagLib::AudioProperties *audio = file.audioProperties();
    const TagLib::Tag *tagSource = file.tag();
    TagLib::File *propertySource = file.file();

    const TagLib::PropertyMap properties = propertySource->properties();
    if (const TagLib::Tag *tag = tagSource) {
        track.title = toQString(tag->title());
        track.artistName = toQString(tag->artist());
        track.albumTitle = toQString(tag->album());
        track.date = firstProperty(properties, {QStringLiteral("DATE")});
        if (track.date.isEmpty() && tag->year() > 0) {
            track.date = QString::number(tag->year());
        }
        track.trackNumber = static_cast<int>(tag->track());
    }

    // TagLib has already parsed the file by now, so its own view of the audio is
    // free. A supported extension that yields no audio properties, or no length,
    // is not playable audio whatever it is named, and saying so here keeps one
    // field the single answer to "may anything use this track?".
    // Length is not evidence: TagLib reports zero for a valid FLAC stream in an
    // Ogg container, among others. A sample rate and a channel count are what
    // actually distinguish audio from a file that merely has the right name.
    if (audio == nullptr || (audio->sampleRate() <= 0 && audio->channels() <= 0)) {
        track.scanError = QStringLiteral("No audio stream");
    }

    if (audio != nullptr) {
        const int bitDepth = readBitsPerSample(audio);
        track.durationMs = static_cast<qint64>(audio->lengthInMilliseconds());
        track.bitrateKbps = audio->bitrate();
        track.sampleRateHz = audio->sampleRate();
        track.channels = audio->channels();
        track.bitDepth = bitDepth;
        if (fullMetadata != nullptr) {
            fullMetadata->bitrateKbps = audio->bitrate();
            fullMetadata->sampleRateHz = audio->sampleRate();
            fullMetadata->channels = audio->channels();
            fullMetadata->bitDepth = bitDepth;
        }
    }

    track.codec = readCodec(audio, suffix);
    if (fullMetadata != nullptr) {
        for (auto it = properties.begin(); it != properties.end(); ++it) {
            QStringList values;
            values.reserve(static_cast<int>(it->second.size()));
            for (const auto &value : it->second) {
                values.append(toQString(value));
            }
            fullMetadata->tags.insert(toQString(it->first), values);
        }
        fullMetadata->codec = track.codec;
    }
    applyProperties(track, properties);
    return track;
}

void TagReader::applyCapturedTags(Track &track, const MetadataBlob::FullMetadata &capture)
{
    TagLib::PropertyMap properties;
    for (auto it = capture.tags.cbegin(); it != capture.tags.cend(); ++it) {
        TagLib::StringList values;
        for (const auto &value : it.value())
            values.append(TagLib::String(value.toStdString(), TagLib::String::UTF8));
        properties.insert(TagLib::String(it.key().toStdString(), TagLib::String::UTF8), values);
    }
    const auto suffix = QFileInfo(track.filename).suffix().toLower();
    const bool mp4 = capture.codec == QStringLiteral("alac") || capture.codec == QStringLiteral("aac")
        || suffix == QStringLiteral("mp4") || suffix == QStringLiteral("m4a") || suffix == QStringLiteral("m4b");
    const auto separator = mp4 ? QStringLiteral(", ") : QStringLiteral(" / ");
    const auto raw = [&](const char *key) {
        return capture.tags.value(QString::fromLatin1(key)).join(separator);
    };
    track.title = raw("TITLE");
    track.artistName = raw("ARTIST");
    track.albumTitle = raw("ALBUM");
    track.date = firstProperty(properties, {QStringLiteral("DATE")});
    track.sampleRateHz = capture.sampleRateHz;
    track.bitrateKbps = capture.bitrateKbps;
    track.channels = capture.channels;
    track.bitDepth = capture.bitDepth;
    if (!capture.codec.isEmpty()) track.codec = capture.codec;
    applyProperties(track, properties);
    track.effectiveRating0To100 = track.rating0To100;
}
