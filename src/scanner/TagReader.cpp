#include "scanner/TagReader.h"

#include <linux/openat2.h>
#include <sys/syscall.h>
#include "core/MediaRef.h"
#include "core/ScanReadWitness.h"

#include "core/Rating.h"
#include "domain/RatingPublicationProof.h"
#include "scanner/TagRating.h"
#include "scanner/FileRatingContainer.h"

#include <QStringList>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <limits>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include <taglib/audioproperties.h>
#include <taglib/fileref.h>
#include <taglib/tfilestream.h>
#include <taglib/tiostream.h>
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

QString joinProperty(const TagLib::PropertyMap &properties, const QStringList &keys,
                     const QString &separator = QStringLiteral("; "))
{
    for (const QString &key : keys) {
        const TagLib::String tagKey(key.toStdString(), TagLib::String::UTF8);
        const auto values = properties[tagKey];
        QStringList nonEmpty;
        for (const auto &entry : values) {
            const QString text = toQString(entry).trimmed();
            if (!text.isEmpty()) nonEmpty.append(text);
        }
        if (!nonEmpty.isEmpty()) return nonEmpty.join(separator);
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
    track.albumArtistName = joinProperty(properties, {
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
        const qsizetype dot = track.filename.lastIndexOf(QLatin1Char('.'));
        track.title = dot >= 0 ? track.filename.left(dot) : track.filename;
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

// Read-only TagLib stream pinned to an open descriptor with bounded I/O and allocation.
class BoundedFdStream final : public TagLib::IOStream {
public:
    BoundedFdStream(int fd, const QByteArray &name, TagLib::offset_t size, std::uint64_t maxBytesRead)
        : m_fd(fd), m_name(name), m_size(size), m_maxBytesRead(maxBytesRead) {}

    TagLib::FileName name() const override { return m_name.constData(); }

    TagLib::ByteVector readBlock(size_t length) override
    {
        if (length == 0 || m_fd < 0 || m_pos < 0 || m_pos >= m_size || m_budgetExhausted || m_ioError != 0)
            return {};
        const std::uint64_t available = static_cast<std::uint64_t>(m_size - m_pos);
        const std::uint64_t want = std::min<std::uint64_t>(static_cast<std::uint64_t>(length), available);
        if (want > m_maxBytesRead - m_bytesRead) {
            m_budgetExhausted = true;
            return {};
        }
        TagLib::ByteVector buffer(static_cast<unsigned int>(want), '\0');
        std::uint64_t total = 0;
        while (total < want) {
            const ssize_t got = ::pread(m_fd, buffer.data() + total,
                static_cast<std::size_t>(want - total),
                static_cast<off_t>(m_pos + static_cast<TagLib::offset_t>(total)));
            if (got < 0) {
                if (errno == EINTR) continue;
                m_ioError = errno;
                return {};
            }
            if (got == 0) break;
            total += static_cast<std::uint64_t>(got);
        }
        m_pos += static_cast<TagLib::offset_t>(total);
        m_bytesRead += total;
        if (total < want) buffer.resize(static_cast<unsigned int>(total));
        return buffer;
    }

    void writeBlock(const TagLib::ByteVector &) override {}
    void insert(const TagLib::ByteVector &, TagLib::offset_t, size_t) override {}
    void removeBlock(TagLib::offset_t, size_t) override {}
    bool readOnly() const override { return true; }
    bool isOpen() const override { return m_fd >= 0 && !m_budgetExhausted && m_ioError == 0; }

    void seek(TagLib::offset_t offset, Position p = Beginning) override
    {
        TagLib::offset_t base = 0;
        switch (p) {
        case Beginning: base = 0; break;
        case Current: base = m_pos; break;
        case End: base = m_size; break;
        }
        TagLib::offset_t target = 0;
        if (__builtin_add_overflow(base, offset, &target) || target < 0) return;
        m_pos = target;
    }

    TagLib::offset_t tell() const override { return m_pos; }
    TagLib::offset_t length() override { return m_size; }
    void truncate(TagLib::offset_t) override {}

    bool budgetExhausted() const { return m_budgetExhausted; }
    int ioError() const { return m_ioError; }

private:
    int m_fd = -1;
    const QByteArray &m_name;
    TagLib::offset_t m_size = 0;
    TagLib::offset_t m_pos = 0;
    std::uint64_t m_bytesRead = 0;
    std::uint64_t m_maxBytesRead = 0;
    bool m_budgetExhausted = false;
    int m_ioError = 0;
};

bool preadBounded(int fd, void *dst, std::size_t size, std::int64_t offset, std::size_t &gotOut, int &ioError)
{
    gotOut = 0;
    auto *out = static_cast<unsigned char *>(dst);
    while (gotOut < size) {
        const ssize_t n = ::pread(fd, out + gotOut, size - gotOut,
            static_cast<off_t>(offset + static_cast<std::int64_t>(gotOut)));
        if (n < 0) {
            if (errno == EINTR) continue;
            ioError = errno;
            return false;
        }
        if (n == 0) break;
        gotOut += static_cast<std::size_t>(n);
    }
    return true;
}

bool isTransientIoError(int err)
{
    return err == EIO || err == ESTALE || err == ENOMEM || err == EAGAIN;
}

// Verify that a FLAC file exposes its "fLaC" marker after bounded ID3v2 skips
// or within a small leading search window before invoking TagLib's full-file scan.
bool hasBoundedFlacMarker(int fd, std::int64_t fileSize, int &ioError)
{
    constexpr std::int64_t maxId3SkipBytes = 20ll * 1024 * 1024;
    constexpr std::size_t maxLinearProbeBytes = 64 * 1024;
    if (fileSize < 4) return false;

    std::array<unsigned char, 10> hdr{};
    std::size_t got = 0;
    std::int64_t pos = 0;
    for (int tagCount = 0; tagCount < 8 && pos + 4 <= fileSize; ++tagCount) {
        const std::size_t want = static_cast<std::size_t>(std::min<std::int64_t>(10, fileSize - pos));
        if (!preadBounded(fd, hdr.data(), want, pos, got, ioError)) return false;
        if (got >= 4 && hdr[0] == 'f' && hdr[1] == 'L' && hdr[2] == 'a' && hdr[3] == 'C')
            return true;
        if (got < 10 || hdr[0] != 'I' || hdr[1] != 'D' || hdr[2] != '3')
            break;
        const unsigned major = hdr[3], minor = hdr[4], flags = hdr[5];
        if (major < 2u || major > 4u || minor == 0xffu) break;
        if ((hdr[6] | hdr[7] | hdr[8] | hdr[9]) >= 0x80u) break;
        const std::int64_t bodyLen = (static_cast<std::int64_t>(hdr[6]) << 21)
            | (static_cast<std::int64_t>(hdr[7]) << 14)
            | (static_cast<std::int64_t>(hdr[8]) << 7)
            | static_cast<std::int64_t>(hdr[9]);
        const std::int64_t footerLen = (major == 4u && (flags & 0x10u) != 0) ? 10 : 0;
        const std::int64_t nextPos = pos + 10 + bodyLen + footerLen;
        if (nextPos <= pos || nextPos > maxId3SkipBytes || nextPos + 4 > fileSize)
            break;
        pos = nextPos;
    }

    const std::size_t probeSize = static_cast<std::size_t>(
        std::min<std::int64_t>(fileSize, static_cast<std::int64_t>(maxLinearProbeBytes)));
    std::vector<unsigned char> probe(probeSize);
    if (!preadBounded(fd, probe.data(), probeSize, 0, got, ioError) || got < 4)
        return false;
    constexpr std::array<unsigned char, 4> flacMagic{'f', 'L', 'a', 'C'};
    const auto end = probe.begin() + static_cast<std::ptrdiff_t>(got);
    return std::search(probe.begin(), end, flacMagic.begin(), flacMagic.end()) != end;
}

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

    const std::string pathFileName = std::filesystem::path(nativePath).filename().string();
    const std::size_t suffixDot = pathFileName.rfind('.');
    const QString suffix = (suffixDot != std::string::npos)
        ? QString::fromUtf8(pathFileName.data() + suffixDot + 1,
                            static_cast<qsizetype>(pathFileName.size() - suffixDot - 1))
              .toLower()
        : QString();
    if (suffix == QLatin1String("flac")) {
        int probeIoErr = 0;
        if (!hasBoundedFlacMarker(fd, before->signature.size, probeIoErr)) {
            if (inconclusive && isTransientIoError(probeIoErr))
                *inconclusive = true;
            metadata = {};
            track = {};
            track.path = path;
            track.scanError = probeIoErr != 0
                ? QStringLiteral("FLAC header read failed")
                : QStringLiteral("No FLAC stream marker within header budget");
            return {};
        }
    }

    // TagLib selects a parser from the original name, while the stream reads
    // the pinned descriptor directly under a bounded I/O and allocation budget.
    constexpr std::uint64_t maxTagLibReadBytes = 24ull * 1024 * 1024;
    {
        const ActiveScanFile active(path);
        BoundedFdStream stream(fd, native, before->signature.size, maxTagLibReadBytes);
        metadata = {};
        track = readStream(path, stream, &metadata, &before->signature);
        if (stream.ioError() != 0) {
            if (inconclusive && isTransientIoError(stream.ioError()))
                *inconclusive = true;
            track.scanError = QStringLiteral("Media tag read failed");
            return {};
        }
        if (stream.budgetExhausted()) {
            track.scanError = QStringLiteral("Media header exceeds read budget");
            return {};
        }
    }
    if (!track.scanError.isEmpty()) return {};
    using ProbeResult = muzaiten::domain::RatingPublicationProof::AudioFrameProbeResult;
    const auto probe = muzaiten::domain::RatingPublicationProof::probeDecodableAudioFrame(
        fd, pathFileName.c_str());
    if (probe != ProbeResult::Decodable) {
        if (probe == ProbeResult::Inconclusive) {
            if (inconclusive) *inconclusive = true;
            track.scanError = QStringLiteral("Audio frame probe inconclusive");
        } else {
            track.scanError = QStringLiteral("No decodable audio frames");
        }
        return {};
    }

    using muzaiten::scanner::detail::RawFdReader;
    using muzaiten::scanner::detail::readRatingContainer;
    RawFdReader media(fd);
    if (media.isValid() && media.seek(0)) {
        if (const auto header = readRatingContainer(media, suffix, false)) {
            const auto compatible = [&](const std::string &key, const std::optional<std::vector<std::string>> &raw) {
                const auto it = metadata.tags.find(key);
                const std::vector<std::string> empty;
                const auto &mapped = it != metadata.tags.end() ? it->second : empty;
                if (!raw) return mapped.empty();
                auto cursor = raw->cbegin();
                for (const auto &value : mapped) {
                    cursor = std::find(cursor, raw->cend(), value);
                    if (cursor == raw->cend()) return false;
                    ++cursor;
                }
                return true;
            };
            const std::string ratingKey("RATING"), fmpsKey("FMPS_RATING");
            if (compatible(ratingKey, header->fields.rating) && compatible(fmpsKey, header->fields.fmps)) {
                const auto set = [&](const std::string &key, const std::optional<std::vector<std::string>> &values) {
                    if (values) metadata.tags[key] = *values;
                    else metadata.tags.erase(key);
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
    const QByteArray pathUtf8 = path.toUtf8();
    const std::filesystem::path rawPath(
        std::string(pathUtf8.constData(), static_cast<std::size_t>(pathUtf8.size())));
    std::error_code absEc;
    const std::filesystem::path absPath = std::filesystem::absolute(rawPath, absEc);
    const std::filesystem::path &effectivePath = absEc ? rawPath : absPath;
    const std::string absStr = effectivePath.string();
    const std::string parentStr = effectivePath.parent_path().string();
    const std::string fileNameStr = effectivePath.filename().string();

    Track track;
    track.path = QString::fromUtf8(absStr.data(), static_cast<qsizetype>(absStr.size()));
    track.parentDir = QString::fromUtf8(parentStr.data(), static_cast<qsizetype>(parentStr.size()));
    track.filename = QString::fromUtf8(fileNameStr.data(), static_cast<qsizetype>(fileNameStr.size()));
    if (signature) {
        track.fileSize = signature->size;
        track.fileMtime = signature->mtimeSeconds;
    } else {
        struct stat st{};
        if (::stat(absStr.c_str(), &st) == 0) {
            track.fileSize = static_cast<qint64>(st.st_size);
            track.fileMtime = static_cast<qint64>(st.st_mtim.tv_sec);
        }
    }
    TagLib::FileRef file(&stream, /*readAudioProperties=*/true);
    if (file.isNull()) {
        track.scanError = QStringLiteral("TagLib could not open file");
        return track;
    }

    const std::size_t dot = fileNameStr.rfind('.');
    const QString suffix = (dot != std::string::npos)
        ? QString::fromUtf8(fileNameStr.data() + dot + 1,
                            static_cast<qsizetype>(fileNameStr.size() - dot - 1))
              .toLower()
        : QString();
    const TagLib::AudioProperties *audio = file.audioProperties();
    const TagLib::Tag *tagSource = file.tag();
    TagLib::File *propertySource = file.file();

    const TagLib::PropertyMap properties = propertySource->properties();
    if (const TagLib::Tag *tag = tagSource) {
        track.title = toQString(tag->title());
        track.artistName = joinProperty(properties, {QStringLiteral("ARTIST")});
        if (track.artistName.isEmpty()) {
            track.artistName = toQString(tag->artist());
        }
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
            std::vector<std::string> values;
            values.reserve(it->second.size());
            for (const auto &value : it->second) {
                values.push_back(toQString(value).toStdString());
            }
            fullMetadata->tags[toQString(it->first).toStdString()] = std::move(values);
        }
        fullMetadata->codec = track.codec.toStdString();
    }
    applyProperties(track, properties);
    return track;
}

void TagReader::applyCapturedTags(Track &track, const MetadataBlob::FullMetadata &capture)
{
    const auto summary = MetadataBlob::summarizeCaptured(capture, track.filename.toStdString());
    const auto q = [](const std::string &s) { return QString::fromStdString(s); };
    track.title = q(summary.title);
    track.artistName = q(summary.artistName);
    track.albumArtistName = q(summary.albumArtistName);
    track.albumTitle = q(summary.albumTitle);
    track.titleSort = q(summary.titleSort);
    track.artistSort = q(summary.artistSort);
    track.albumArtistSort = q(summary.albumArtistSort);
    track.albumSort = q(summary.albumSort);
    track.date = q(summary.date);
    track.originalDate = q(summary.originalDate);
    track.trackNumber = summary.trackNumber;
    track.trackTotal = summary.trackTotal;
    track.discNumber = summary.discNumber;
    track.discTotal = summary.discTotal;
    track.sampleRateHz = summary.sampleRateHz;
    track.bitrateKbps = summary.bitrateKbps;
    track.channels = summary.channels;
    track.bitDepth = summary.bitDepth;
    if (!summary.codec.empty()) track.codec = q(summary.codec);
    if (summary.rating0To100 >= 0) {
        track.rating0To100 = summary.rating0To100;
        track.ratingSource = summary.ratingSource;
    }
    track.musicBrainz.artistId = q(summary.mbArtistId);
    track.musicBrainz.albumArtistId = q(summary.mbAlbumArtistId);
    track.musicBrainz.releaseId = q(summary.mbReleaseId);
    track.musicBrainz.releaseGroupId = q(summary.mbReleaseGroupId);
    track.musicBrainz.recordingId = q(summary.mbRecordingId);
    track.musicBrainz.trackId = q(summary.mbTrackId);
    track.musicBrainz.workId = q(summary.mbWorkId);
    track.effectiveRating0To100 = track.rating0To100;
}
