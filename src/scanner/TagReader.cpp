#include "scanner/TagReader.h"

#include <linux/openat2.h>
#include <sys/syscall.h>
#include "core/MediaRef.h"
#include "core/Rating.h"
#include "core/ScanReadWitness.h"
#include "domain/RatingPublicationProof.h"
#include "native/Utf8.h"
#include "scanner/FileRatingContainer.h"
#include "scanner/TagRating.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>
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

std::string toUtf8(const TagLib::String &value)
{
    return value.to8Bit(true);
}

std::string firstProperty(const TagLib::PropertyMap &properties, std::initializer_list<std::string_view> keys)
{
    for (const std::string_view key : keys) {
        const TagLib::String tagKey(std::string(key), TagLib::String::UTF8);
        const auto values = properties[tagKey];
        if (!values.isEmpty()) {
            const std::string value = muzaiten::native::trimUnicode(toUtf8(values.front()));
            if (!value.empty()) {
                return value;
            }
        }
    }
    return {};
}

std::string joinProperty(const TagLib::PropertyMap &properties, std::initializer_list<std::string_view> keys,
                         std::string_view separator = "; ")
{
    for (const std::string_view key : keys) {
        const TagLib::String tagKey(std::string(key), TagLib::String::UTF8);
        const auto values = properties[tagKey];
        std::string joined;
        bool any = false;
        for (const auto &entry : values) {
            const std::string text = muzaiten::native::trimUnicode(toUtf8(entry));
            if (!text.empty()) {
                if (any) joined.append(separator);
                joined.append(text);
                any = true;
            }
        }
        if (any) return joined;
    }
    return {};
}

int parseIntStrict(std::string_view value)
{
    int parsed = 0;
    const auto [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(), parsed);
    return (ec == std::errc() && ptr == value.data() + value.size()) ? parsed : 0;
}

int firstIntProperty(const TagLib::PropertyMap &properties, std::initializer_list<std::string_view> keys)
{
    return parseIntStrict(firstProperty(properties, keys));
}

int firstTrackPart(const TagLib::PropertyMap &properties, std::initializer_list<std::string_view> keys)
{
    const std::string value = firstProperty(properties, keys);
    const std::size_t slash = value.find('/');
    const std::string_view first = slash == std::string::npos
        ? std::string_view(value)
        : std::string_view(value).substr(0, slash);
    return parseIntStrict(muzaiten::native::trim(first));
}

// ID3 and MP4 hold the total in the same field as the number, as in "3/12".
int totalPart(const TagLib::PropertyMap &properties, std::initializer_list<std::string_view> totals,
              std::initializer_list<std::string_view> numbers)
{
    if (const int total = firstIntProperty(properties, totals)) return total;
    const std::string value = firstProperty(properties, numbers);
    const std::size_t slash = value.find('/');
    return slash == std::string::npos ? 0 : parseIntStrict(muzaiten::native::trim(std::string_view(value).substr(slash + 1)));
}

void applyProperties(Track &track, const TagLib::PropertyMap &properties)
{
    track.albumArtistName = joinProperty(properties, {
        "ALBUMARTIST",
        "ALBUM ARTIST",
        "ALBUM_ARTIST",
    });
    if (track.albumArtistName.empty()) {
        track.albumArtistName = track.artistName;
    }

    // Sort/reading names (often romaji/kana for non-Latin titles via MusicBrainz).
    // Combine the standard *SORT tag with the Classical Extras "*SORTEN" variant
    // (a latin/romaji transliteration) when present; both feed search recall.
    const auto sortName = [&](std::string_view key) {
        const std::string primary = firstProperty(properties, {key});
        const std::string latinKey = std::string(key) + "EN";
        const std::string latin = firstProperty(properties, {latinKey});
        if (latin.empty() || latin == primary) {
            return primary;
        }
        return primary.empty() ? latin : primary + ' ' + latin;
    };
    track.titleSort       = sortName("TITLESORT");
    track.artistSort      = sortName("ARTISTSORT");
    track.albumArtistSort = sortName("ALBUMARTISTSORT");
    track.albumSort       = sortName("ALBUMSORT");

    const TagRatingReadResult rating = readRating(properties);
    if (rating.rating0To100 >= 0) {
        track.rating0To100 = rating.rating0To100;
        track.ratingSource = rating.source;
    }

    track.trackNumber = track.trackNumber == 0 ? firstTrackPart(properties, {"TRACKNUMBER", "TRACK"}) : track.trackNumber;
    track.trackTotal = totalPart(properties, {"TRACKTOTAL", "TOTALTRACKS"}, {"TRACKNUMBER", "TRACK"});
    track.discNumber = firstTrackPart(properties, {"DISCNUMBER", "DISC"});
    track.discTotal = totalPart(properties, {"DISCTOTAL", "TOTALDISCS"}, {"DISCNUMBER", "DISC"});
    track.originalDate = firstProperty(properties, {"ORIGINALDATE", "ORIGINALYEAR"});

    track.musicBrainz.artistId = firstProperty(properties, {"MUSICBRAINZ_ARTISTID"});
    track.musicBrainz.albumArtistId = firstProperty(properties, {"MUSICBRAINZ_ALBUMARTISTID"});
    track.musicBrainz.releaseId = firstProperty(properties, {"MUSICBRAINZ_ALBUMID", "MUSICBRAINZ_RELEASEID"});
    track.musicBrainz.releaseGroupId = firstProperty(properties, {"MUSICBRAINZ_RELEASEGROUPID"});
    track.musicBrainz.recordingId = firstProperty(properties, {"MUSICBRAINZ_TRACKID", "MUSICBRAINZ_RECORDINGID"});
    track.musicBrainz.trackId = firstProperty(properties, {"MUSICBRAINZ_RELEASETRACKID"});
    track.musicBrainz.workId = firstProperty(properties, {"MUSICBRAINZ_WORKID"});

    if (track.title.empty()) {
        const std::size_t dot = track.filename.rfind('.');
        track.title = dot != std::string::npos ? track.filename.substr(0, dot) : track.filename;
    }
    if (track.albumTitle.empty()) {
        track.albumTitle = "[unknown album]";
    }
    if (track.artistName.empty()) {
        track.artistName = "[unknown artist]";
    }
    if (track.albumArtistName.empty()) {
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
std::string readCodec(const TagLib::AudioProperties *audio, const std::string &suffix)
{
    if (audio == nullptr) {
        return suffix;
    }
    if (dynamic_cast<const TagLib::Vorbis::Properties *>(audio) != nullptr) {
        return "vorbis";
    }
    if (dynamic_cast<const TagLib::Ogg::Opus::Properties *>(audio) != nullptr) {
        return "opus";
    }
    if (dynamic_cast<const TagLib::Ogg::Speex::Properties *>(audio) != nullptr) {
        return "speex";
    }
    if (dynamic_cast<const TagLib::FLAC::Properties *>(audio) != nullptr) {
        return "flac";
    }
    if (const auto *p = dynamic_cast<const TagLib::MP4::Properties *>(audio)) {
        switch (p->codec()) {
        case TagLib::MP4::Properties::ALAC:
            return "alac";
        case TagLib::MP4::Properties::AAC:
            return "aac";
        default:
            return suffix;
        }
    }
    if (dynamic_cast<const TagLib::DSDIFF::Properties *>(audio) != nullptr) {
        return "dff";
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
thread_local std::string g_currentScanFile;

struct ActiveScanFile {
    explicit ActiveScanFile(const std::string &path) { g_currentScanFile = path; }
    ~ActiveScanFile() { g_currentScanFile.clear(); }
};

// Read-only TagLib stream pinned to an open descriptor with bounded I/O and allocation.
class BoundedFdStream final : public TagLib::IOStream {
public:
    BoundedFdStream(int fd, const std::string &name, TagLib::offset_t size, std::uint64_t maxBytesRead)
        : m_fd(fd), m_name(name), m_size(size), m_maxBytesRead(maxBytesRead) {}

    TagLib::FileName name() const override { return m_name.c_str(); }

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
    const std::string &m_name;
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

// Bytes that a leading ID3 tag and the FLAC metadata blocks say they hold, and
// that the file can hold. Embedded artwork makes up nearly all of a large one.
std::uint64_t declaredTagBytes(int fd, std::int64_t fileSize)
{
    std::int64_t pos = 0;
    std::array<unsigned char, 10> id3{};
    std::size_t got = 0;
    int error = 0;
    if (preadBounded(fd, id3.data(), id3.size(), 0, got, error) && got == id3.size()
        && id3[0] == 'I' && id3[1] == 'D' && id3[2] == '3')
        pos = 10 + ((id3[6] & 0x7f) << 21 | (id3[7] & 0x7f) << 14 | (id3[8] & 0x7f) << 7 | (id3[9] & 0x7f));

    std::array<unsigned char, 4> block{};
    const auto readBlock = [&] {
        return preadBounded(fd, block.data(), block.size(), pos, got, error) && got == block.size();
    };
    if (readBlock() && block == std::array<unsigned char, 4>{'f', 'L', 'a', 'C'}) {
        pos += 4;
        constexpr int maxBlocks = 1024;
        for (int i = 0; i < maxBlocks && pos < fileSize && readBlock(); ++i) {
            pos += 4 + (block[1] << 16 | block[2] << 8 | block[3]);
            if ((block[0] & 0x80) != 0) break;
        }
    }
    return static_cast<std::uint64_t>(std::clamp<std::int64_t>(pos, 0, fileSize));
}

} // namespace

std::string TagReader::currentScanFile()
{
    return g_currentScanFile;
}

Track TagReader::read(const std::string &path, MetadataBlob::FullMetadata *fullMetadata) const
{
    if (isExtensionMedia(path)) {
        Track track;
        track.path = path;
        track.scanError = "Extension media has no local file tags";
        return track;
    }
    const ActiveScanFile active(path);
    TagLib::FileStream stream(path.c_str(), /*openReadOnly=*/true);
    return readStream(path, stream, fullMetadata);
}

std::optional<ScanReadWitness> TagReader::readObserved(const std::string &nativePath,
    const ScanFileSignature &expected, Track &track, MetadataBlob::FullMetadata &metadata,
    bool rejectSymlinkAncestors, bool *inconclusive) const
{
    if (inconclusive) *inconclusive = false;
    if (!muzaiten::native::isValidUtf8(nativePath) || isExtensionMedia(nativePath)) return {};
    const auto selected = scanPathWitness(nativePath);
    if (!selected || selected->signature != expected) return {};
    constexpr auto flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
    const open_how how{flags, 0, RESOLVE_NO_SYMLINKS};
    const int fd = rejectSymlinkAncestors
        ? static_cast<int>(syscall(SYS_openat2, AT_FDCWD, nativePath.c_str(), &how, sizeof how))
        : open(nativePath.c_str(), flags);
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
    const std::string suffix = (suffixDot != std::string::npos)
        ? muzaiten::native::toLowerAscii(std::string_view(pathFileName).substr(suffixDot + 1))
        : std::string();
    if (suffix == "flac") {
        int probeIoErr = 0;
        if (!hasBoundedFlacMarker(fd, before->signature.size, probeIoErr)) {
            if (inconclusive && isTransientIoError(probeIoErr))
                *inconclusive = true;
            metadata = {};
            track = {};
            track.path = nativePath;
            track.scanError = probeIoErr != 0
                ? "FLAC header read failed"
                : "No FLAC stream marker within header budget";
            return {};
        }
    }

    // TagLib selects a parser from the original name, while the stream reads
    // the pinned descriptor directly under a bounded I/O and allocation budget.
    // A tag may take its own size on top, so large artwork does not hide a song.
    constexpr std::uint64_t maxDeclaredTagBytes = 128ull * 1024 * 1024;
    const std::uint64_t maxTagLibReadBytes = 24ull * 1024 * 1024
        + std::min(maxDeclaredTagBytes, declaredTagBytes(fd, before->signature.size));
    {
        const ActiveScanFile active(nativePath);
        BoundedFdStream stream(fd, nativePath, before->signature.size, maxTagLibReadBytes);
        metadata = {};
        track = readStream(nativePath, stream, &metadata, &before->signature);
        if (stream.ioError() != 0) {
            if (inconclusive && isTransientIoError(stream.ioError()))
                *inconclusive = true;
            track.scanError = "Media tag read failed";
            return {};
        }
        if (stream.budgetExhausted()) {
            track.scanError = "Media header exceeds read budget";
            return {};
        }
    }
    if (!track.scanError.empty()) return {};
    using ProbeResult = muzaiten::domain::RatingPublicationProof::AudioFrameProbeResult;
    const auto probe = muzaiten::domain::RatingPublicationProof::probeDecodableAudioFrame(
        fd, pathFileName.c_str());
    if (probe != ProbeResult::Decodable) {
        if (probe == ProbeResult::Inconclusive) {
            if (inconclusive) *inconclusive = true;
            track.scanError = "Audio frame probe inconclusive";
        } else {
            track.scanError = "No decodable audio frames";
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

Track TagReader::readStream(const std::string &path, TagLib::IOStream &stream, MetadataBlob::FullMetadata *fullMetadata,
    const ScanFileSignature *signature) const
{
    const std::filesystem::path rawPath(path);
    std::error_code absEc;
    const std::filesystem::path absPath = std::filesystem::absolute(rawPath, absEc);
    const std::filesystem::path &effectivePath = absEc ? rawPath : absPath;
    const std::string absStr = effectivePath.string();
    const std::string parentStr = effectivePath.parent_path().string();
    const std::string fileNameStr = effectivePath.filename().string();

    Track track;
    track.path = absStr;
    track.parentDir = parentStr;
    track.filename = fileNameStr;
    if (signature) {
        track.fileSize = signature->size;
        track.fileMtime = signature->mtimeSeconds;
    } else {
        struct stat st{};
        if (::stat(absStr.c_str(), &st) == 0) {
            track.fileSize = static_cast<std::int64_t>(st.st_size);
            track.fileMtime = static_cast<std::int64_t>(st.st_mtim.tv_sec);
        }
    }
    TagLib::FileRef file(&stream, /*readAudioProperties=*/true);
    if (file.isNull()) {
        track.scanError = "TagLib could not open file";
        return track;
    }

    const std::size_t dot = fileNameStr.rfind('.');
    const std::string suffix = (dot != std::string::npos)
        ? muzaiten::native::toLowerAscii(std::string_view(fileNameStr).substr(dot + 1))
        : std::string();
    const TagLib::AudioProperties *audio = file.audioProperties();
    const TagLib::Tag *tagSource = file.tag();
    TagLib::File *propertySource = file.file();

    const TagLib::PropertyMap properties = propertySource->properties();
    if (const TagLib::Tag *tag = tagSource) {
        track.title = toUtf8(tag->title());
        track.artistName = joinProperty(properties, {"ARTIST"});
        if (track.artistName.empty()) {
            track.artistName = toUtf8(tag->artist());
        }
        track.albumTitle = toUtf8(tag->album());
        track.date = firstProperty(properties, {"DATE"});
        if (track.date.empty() && tag->year() > 0) {
            track.date = std::to_string(tag->year());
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
        track.scanError = "No audio stream";
    }

    if (audio != nullptr) {
        const int bitDepth = readBitsPerSample(audio);
        track.durationMs = static_cast<std::int64_t>(audio->lengthInMilliseconds());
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
                values.push_back(toUtf8(value));
            }
            fullMetadata->tags[toUtf8(it->first)] = std::move(values);
        }
        fullMetadata->codec = track.codec;
    }
    applyProperties(track, properties);
    return track;
}

void TagReader::applyCapturedTags(Track &track, const MetadataBlob::FullMetadata &capture)
{
    const auto summary = MetadataBlob::summarizeCaptured(capture, track.filename);
    track.title = summary.title;
    track.artistName = summary.artistName;
    track.albumArtistName = summary.albumArtistName;
    track.albumTitle = summary.albumTitle;
    track.titleSort = summary.titleSort;
    track.artistSort = summary.artistSort;
    track.albumArtistSort = summary.albumArtistSort;
    track.albumSort = summary.albumSort;
    track.date = summary.date;
    track.originalDate = summary.originalDate;
    track.trackNumber = summary.trackNumber;
    track.trackTotal = summary.trackTotal;
    track.discNumber = summary.discNumber;
    track.discTotal = summary.discTotal;
    track.sampleRateHz = summary.sampleRateHz;
    track.bitrateKbps = summary.bitrateKbps;
    track.channels = summary.channels;
    track.bitDepth = summary.bitDepth;
    if (!summary.codec.empty()) track.codec = summary.codec;
    if (summary.rating0To100 >= 0) {
        track.rating0To100 = summary.rating0To100;
        track.ratingSource = summary.ratingSource;
    }
    track.musicBrainz.artistId = summary.mbArtistId;
    track.musicBrainz.albumArtistId = summary.mbAlbumArtistId;
    track.musicBrainz.releaseId = summary.mbReleaseId;
    track.musicBrainz.releaseGroupId = summary.mbReleaseGroupId;
    track.musicBrainz.recordingId = summary.mbRecordingId;
    track.musicBrainz.trackId = summary.mbTrackId;
    track.musicBrainz.workId = summary.mbWorkId;
    track.effectiveRating0To100 = track.rating0To100;
}
