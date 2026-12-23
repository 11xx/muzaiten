#include "scanner/FileRatingContainer.h"

#include "native/BinaryStream.h"
#include "native/Utf8.h"

#include <sodium/crypto_hash_sha256.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace muzaiten::scanner::detail {

static_assert(sizeof(std::array<std::uint8_t, 128>) >= sizeof(crypto_hash_sha256_state));
static_assert(alignof(std::uint64_t) >= alignof(crypto_hash_sha256_state));

RawFdReader::RawFdReader(int fd)
    : m_fd(fd)
{
    if (m_fd >= 0) {
        struct stat st{};
        if (::fstat(m_fd, &st) == 0 && st.st_size >= 0) {
            m_size = static_cast<qint64>(st.st_size);
        } else {
            m_fd = -1;
        }
    }
}

bool RawFdReader::seek(qint64 pos) noexcept
{
    if (m_fd < 0 || pos < 0 || pos > m_size) {
        return false;
    }
    m_pos = pos;
    return true;
}

qint64 RawFdReader::readInto(char *buffer, qint64 maxBytes)
{
    if (m_fd < 0 || maxBytes <= 0 || m_pos >= m_size) {
        return 0;
    }
    const qint64 want = std::min(maxBytes, m_size - m_pos);
    qint64 total = 0;
    while (total < want) {
        const ssize_t n = ::pread(m_fd, buffer + total, static_cast<std::size_t>(want - total),
                                  static_cast<off_t>(m_pos + total));
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) break;
        total += static_cast<qint64>(n);
    }
    m_pos += total;
    return total;
}

QByteArray RawFdReader::read(qint64 maxBytes)
{
    if (m_fd < 0 || maxBytes <= 0 || m_pos >= m_size) {
        return {};
    }
    const qint64 want = std::min(maxBytes, m_size - m_pos);
    QByteArray out(static_cast<qsizetype>(want), Qt::Uninitialized);
    const qint64 got = readInto(out.data(), want);
    if (got <= 0) {
        return {};
    }
    out.truncate(static_cast<qsizetype>(got));
    return out;
}

QByteArray RawFdReader::peek(qint64 maxBytes) const
{
    if (m_fd < 0 || maxBytes <= 0 || m_pos >= m_size) {
        return {};
    }
    const qint64 want = std::min(maxBytes, m_size - m_pos);
    QByteArray out(static_cast<qsizetype>(want), Qt::Uninitialized);
    qint64 total = 0;
    while (total < want) {
        const ssize_t n = ::pread(m_fd, out.data() + total, static_cast<std::size_t>(want - total),
                                  static_cast<off_t>(m_pos + total));
        if (n < 0) {
            if (errno == EINTR) continue;
            return {};
        }
        if (n == 0) break;
        total += static_cast<qint64>(n);
    }
    out.truncate(static_cast<qsizetype>(total));
    return out;
}

Sha256Stream::Sha256Stream()
{
    ::crypto_hash_sha256_init(reinterpret_cast<crypto_hash_sha256_state *>(m_state.data()));
}

void Sha256Stream::addData(QByteArrayView data)
{
    if (data.empty()) {
        return;
    }
    ::crypto_hash_sha256_update(
        reinterpret_cast<crypto_hash_sha256_state *>(m_state.data()),
        reinterpret_cast<const unsigned char *>(data.data()),
        static_cast<unsigned long long>(data.size()));
}

QByteArray Sha256Stream::result()
{
    QByteArray out(crypto_hash_sha256_BYTES, Qt::Uninitialized);
    crypto_hash_sha256_state copy = *reinterpret_cast<const crypto_hash_sha256_state *>(m_state.data());
    ::crypto_hash_sha256_final(&copy, reinterpret_cast<unsigned char *>(out.data()));
    return out;
}

namespace {

bool writeAllFd(int fd, QByteArrayView bytes)
{
    qsizetype offset = 0;
    while (offset < bytes.size()) {
        const ssize_t n = ::write(fd, bytes.data() + offset,
                                  static_cast<std::size_t>(bytes.size() - offset));
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        offset += static_cast<qsizetype>(n);
    }
    return true;
}

using Error = RatingLayoutError;
using namespace Qt::StringLiterals;
constexpr qsizetype maxHeaderBytes = 16 * 1024 * 1024;
constexpr qsizetype maxRatingTextBytes = 256 * 1024;
constexpr qsizetype maxCommentFields = 65536;

quint32 little32(QByteArrayView data) { return muzaiten::native::readLe32(data.data()); }
quint32 big32(QByteArrayView data) { return muzaiten::native::readBe32(data.data()); }

void appendLittle32(QByteArray &out, quint32 value)
{
    std::array<char, 4> bytes;
    muzaiten::native::writeLe32(bytes.data(), value);
    out.append(bytes.data(), bytes.size());
}

void appendBig32(QByteArray &out, quint32 value)
{
    std::array<char, 4> bytes;
    muzaiten::native::writeBe32(bytes.data(), value);
    out.append(bytes.data(), bytes.size());
}

std::optional<QString> decodeStrictUtf8(QByteArrayView text)
{
    const std::string_view sv(text.data(), static_cast<std::size_t>(text.size()));
    auto utf16 = muzaiten::native::utf8ToUtf16Strict(sv);
    if (!utf16) {
        return {};
    }
    return QString(reinterpret_cast<const QChar *>(utf16->data()), static_cast<qsizetype>(utf16->size()));
}

std::optional<QString> decodeStrictUtf16(QByteArrayView text, bool littleEndian)
{
    if (text.size() % 2 != 0) {
        return {};
    }
    const qsizetype count = text.size() / 2;
    std::vector<char16_t> units;
    units.reserve(static_cast<std::size_t>(count));
    for (qsizetype i = 0; i < count; ++i) {
        const uint16_t u = littleEndian
            ? muzaiten::native::readLe16(text.data() + i * 2)
            : muzaiten::native::readBe16(text.data() + i * 2);
        units.push_back(static_cast<char16_t>(u));
    }
    for (std::size_t i = 0; i < units.size(); ++i) {
        const uint16_t u = static_cast<uint16_t>(units[i]);
        if (u >= 0xD800u && u <= 0xDBFFu) {
            if (i + 1 >= units.size()) return {};
            const uint16_t low = static_cast<uint16_t>(units[++i]);
            if (low < 0xDC00u || low > 0xDFFFu) return {};
        } else if (u >= 0xDC00u && u <= 0xDFFFu) {
            return {};
        }
    }
    return QString(reinterpret_cast<const QChar *>(units.data()), static_cast<qsizetype>(units.size()));
}

uint byte(char value) { return static_cast<unsigned char>(value); }

QByteArrayView take(QByteArrayView &input, qsizetype size)
{
    if (size < 0 || size > input.size())
        return {};
    const auto prefix = input.first(size);
    input.slice(size);
    return prefix;
}

std::optional<QByteArrayView> takeLengthPrefixed(QByteArrayView &input)
{
    const auto length = take(input, 4);
    if (length.isNull()) return {};
    const auto bytes = take(input, little32(length));
    if (bytes.isNull()) return {};
    return bytes;
}

void appendLengthPrefixed(QByteArray &out, QByteArrayView value)
{
    appendLittle32(out, static_cast<quint32>(value.size()));
    out.append(value);
}

std::optional<std::vector<std::string>> *ratingField(FileRatingFields &fields, QByteArrayView key)
{
    if (key.compare("RATING", Qt::CaseInsensitive) == 0) return &fields.rating;
    if (key.compare("FMPS_RATING", Qt::CaseInsensitive) == 0) return &fields.fmps;
    return nullptr;
}

void addValue(std::optional<std::vector<std::string>> &field, QString value)
{
    if (!field) field.emplace();
    field->push_back(value.toStdString());
}

struct Comments {
    QByteArray preserved, replacement;
};

std::expected<Comments, Error> comments(QByteArrayView input, FileRatingFields &fields,
    bool rawWitness, const FileRatingFields *desired, bool opus)
{
    Comments result;
    const auto vendor = takeLengthPrefixed(input);
    const auto count = take(input, 4);
    if (!vendor || count.isNull()) return std::unexpected(Error::Malformed);
    const auto length = little32(count);
    if (length > maxCommentFields) return std::unexpected(Error::TooLarge);
    QByteArray others;
    quint32 otherCount = 0;
    qsizetype ratingBytes = 0;
    for (quint32 i = 0; i < length; ++i) {
        const auto entry = takeLengthPrefixed(input);
        if (!entry) return std::unexpected(Error::Malformed);
        const auto eq = entry->indexOf('=');
        if (eq < 0) return std::unexpected(Error::Malformed);
        if (auto *field = ratingField(fields, entry->first(eq))) {
            const auto text = entry->sliced(eq + 1);
            ratingBytes += text.size();
            if (ratingBytes > maxRatingTextBytes) return std::unexpected(Error::TooLarge);
            auto value = decodeStrictUtf8(text);
            if (!value) return std::unexpected(Error::Unsupported);
            addValue(*field, std::move(*value));
        } else {
            ++otherCount;
            if (rawWitness) appendLengthPrefixed(others, *entry);
        }
    }
    if (!opus && !input.empty()) return std::unexpected(Error::Malformed);
    if (!rawWitness) return result;
    appendLengthPrefixed(result.preserved, *vendor);
    appendLittle32(result.preserved, otherCount);
    result.preserved.append(others).append(input);
    if (desired) {
        appendLengthPrefixed(result.replacement, *vendor);
        const auto numberOfValues = [](const auto &field) { return field ? static_cast<quint32>(field->size()) : 0u; };
        appendLittle32(result.replacement, otherCount + numberOfValues(desired->rating) + numberOfValues(desired->fmps));
        result.replacement.append(others);
        const auto append = [&](const auto &field, QByteArrayView key) {
            if (!field) return;
            for (const auto &value : *field) {
                QByteArray entry(key.data(), key.size());
                appendLengthPrefixed(result.replacement,
                    entry.append('=').append(value.data(), static_cast<qsizetype>(value.size())));
            }
        };
        append(desired->rating, "RATING");
        append(desired->fmps, "FMPS_RATING");
        result.replacement.append(input);
    }
    return result;
}

void appendFlacBlock(QByteArray &out, uint typeAndLast, QByteArrayView bytes)
{
    appendBig32(out, (typeAndLast << 24) | static_cast<quint32>(bytes.size()));
    out.append(bytes);
}

std::optional<quint32> syncsafe(QByteArrayView field)
{
    quint32 result = 0;
    for (const auto character : field) {
        const auto part = byte(character);
        if (part > 127) return {};
        result = (result << 7) | part;
    }
    return result;
}

std::expected<RatingContainerHeader, Error> flac(RawFdReader &file, bool rawWitness, const FileRatingFields *desired)
{
    const auto magic = file.read(4);
    if (magic.size() != 4) return std::unexpected(Error::Unsupported);
    if (magic != "fLaC") {
        // Read-only observation may skip a validated leading ID3v2 header.
        // Write staging keeps rejecting ID3-prefixed FLAC containers.
        if (rawWitness || desired || !magic.startsWith("ID3"))
            return std::unexpected(Error::Unsupported);
        const auto rest = file.read(6);
        if (rest.size() != 6) return std::unexpected(Error::Malformed);
        const uint versionMajor = byte(magic[3]);
        const uint versionMinor = byte(rest[0]);
        const uint flags = byte(rest[1]);
        const auto sizeBytes = QByteArrayView(rest).sliced(2, 4);
        const auto bodySize = syncsafe(sizeBytes);
        if (versionMajor < 2u || versionMajor > 4u || versionMinor == 0xffu || !bodySize)
            return std::unexpected(Error::Malformed);
        const uint reservedFlags = versionMajor == 2u ? 0x3fu : versionMajor == 3u ? 0x1fu : 0x0fu;
        if ((flags & reservedFlags) != 0)
            return std::unexpected(Error::Malformed);
        const bool hasFooter = versionMajor == 4u && (flags & 0x10u) != 0;
        const qint64 footerOffset = 10 + static_cast<qint64>(*bodySize);
        const qint64 id3Size = footerOffset + (hasFooter ? 10 : 0);
        if (id3Size + 4 > maxHeaderBytes) return std::unexpected(Error::TooLarge);
        if (id3Size + 4 > file.size()) return std::unexpected(Error::Malformed);
        if (hasFooter) {
            if (!file.seek(footerOffset)) return std::unexpected(Error::Io);
            const auto footer = file.read(10);
            if (footer.size() != 10) return std::unexpected(Error::Malformed);
            if (!footer.startsWith("3DI")
                || byte(footer[3]) != versionMajor
                || byte(footer[4]) != versionMinor
                || byte(footer[5]) != flags
                || QByteArrayView(footer).sliced(6, 4) != sizeBytes)
                return std::unexpected(Error::Malformed);
        } else if (!file.seek(id3Size)) {
            return std::unexpected(Error::Io);
        }
        if (file.read(4) != "fLaC") return std::unexpected(Error::Unsupported);
    }
    RatingContainerHeader result;
    if (rawWitness) result.original = result.preserved = QByteArrayLiteral("fLaC");
    if (desired) result.replacement = QByteArrayLiteral("fLaC");
    bool first = true, hasComments = false, last = false;
    for (int block = 0; !last; ++block) {
        const auto header = file.read(4);
        if (header.size() != 4) return std::unexpected(Error::Malformed);
        const uint typeAndLast = byte(header[0]), type = typeAndLast & 127u;
        const auto length = big32(header) & 0xffffffu;
        if (file.pos() + length > file.size()) return std::unexpected(Error::Malformed);
        if (block > 1024 || file.pos() + length > maxHeaderBytes) return std::unexpected(Error::TooLarge);
        if (type == 127 || (first && (type != 0 || length != 34)) || (!first && type == 0))
            return std::unexpected(Error::Malformed);
        first = false;
        last = (typeAndLast & 128u) != 0;
        if (type != 4 && !rawWitness) {
            if (!file.seek(file.pos() + length)) return std::unexpected(Error::Io);
            continue;
        }
        const auto data = file.read(length);
        if (data.size() != length) return std::unexpected(Error::Io);
        if (rawWitness) result.original.append(header).append(data);
        if (type != 4) {
            if (rawWitness) result.preserved.append(header).append(data);
            if (desired) result.replacement.append(header).append(data);
            continue;
        }
        if (hasComments) return std::unexpected(Error::Unsupported);
        hasComments = true;
        const auto parsed = comments(data, result.fields, rawWitness, desired, false);
        if (!parsed) return std::unexpected(parsed.error());
        if (rawWitness) appendFlacBlock(result.preserved, typeAndLast, parsed->preserved);
        if (desired) {
            if (parsed->replacement.size() > 0xffffff) return std::unexpected(Error::TooLarge);
            appendFlacBlock(result.replacement, typeAndLast, parsed->replacement);
        }
    }
    if (!hasComments && rawWitness) return std::unexpected(Error::Unsupported);
    return result;
}

void appendSyncsafe(QByteArray &out, quint32 value)
{
    for (const auto shift : {21, 14, 7, 0})
        out.append(static_cast<char>((value >> shift) & 127u));
}

enum class Id3Utf16Endian { Unspecified, Little, Big };

std::optional<QString> decodeId3(QByteArrayView text, uint encoding, Id3Utf16Endian &endian)
{
    if (encoding == 0) return QString::fromLatin1(text);
    if (encoding == 1) {
        if (text.startsWith(QByteArrayView("\xff\xfe", 2))) {
            endian = Id3Utf16Endian::Little;
            text.slice(2);
        } else if (text.startsWith(QByteArrayView("\xfe\xff", 2))) {
            endian = Id3Utf16Endian::Big;
            text.slice(2);
        }
        if (endian == Id3Utf16Endian::Unspecified) {
            if (!text.empty()) return {};
            return QString();
        }
        return decodeStrictUtf16(text, endian == Id3Utf16Endian::Little);
    }
    if (encoding == 2) {
        return decodeStrictUtf16(text, false);
    }
    return decodeStrictUtf8(text);
}

std::expected<bool, Error> id3Rating(QByteArrayView payload, FileRatingFields &fields, qsizetype &ratingBytes)
{
    if (payload.empty() || byte(payload.front()) > 3) return std::unexpected(Error::Unsupported);
    const auto encoding = byte(payload.front());
    const qsizetype unit = encoding == 1 || encoding == 2 ? 2 : 1;
    payload.slice(1);
    if (payload.size() % unit != 0) return std::unexpected(Error::Malformed);
    const auto separator = [unit](QByteArrayView text) {
        for (qsizetype i = 0; i < text.size(); i += unit) {
            if (text[i] == '\0' && (unit == 1 || text[i + 1] == '\0')) return i;
        }
        return text.size();
    };
    auto endian = Id3Utf16Endian::Unspecified;
    const auto endDescription = separator(payload);
    const auto desc = decodeId3(payload.first(endDescription), encoding, endian);
    if (!desc) return std::unexpected(Error::Unsupported);
    const auto key = desc->toUtf8();
    auto *field = ratingField(fields, key);
    if (!field) {
        const auto alias = key.indexOf("::");
        if (alias >= 0 && ratingField(fields, QByteArrayView(key).sliced(alias + 2)))
            return std::unexpected(Error::Unsupported);
        return false;
    }
    // A description with no value is still a present, invalid property.
    if (!*field) field->emplace();
    if (endDescription == payload.size()) return true;
    payload.slice(endDescription + unit);
    ratingBytes += payload.size();
    if (ratingBytes > maxRatingTextBytes) return std::unexpected(Error::TooLarge);
    for (;;) {
        const auto end = separator(payload);
        auto value = decodeId3(payload.first(end), encoding, endian);
        if (!value) return std::unexpected(Error::Unsupported);
        addValue(*field, std::move(*value));
        if (end == payload.size()) break;
        payload.slice(end + unit);
        // ID3 text producers can terminate the last field. Interior nulls
        // still delimit values, including a real empty field.
        if (payload.empty()) break;
    }
    return true;
}

// Chapter and seek frames can address bytes from the start of the file.
// Opaque frames also keep their original audio offset.
bool offsetIndependentFrame(QByteArrayView id)
{
    return id.startsWith('T') || id.startsWith('W') || id == "APIC"
        || id == "COMM" || id == "USLT" || id == "POPM";
}

std::expected<RatingContainerHeader, Error> mp3(RawFdReader &file, bool rawWitness, const FileRatingFields *desired)
{
    RatingContainerHeader result;
    QByteArray header = file.peek(10);
    QByteArray originalFrames, others;
    bool fixedAudioOffset = false;
    uint version = 0;
    if (header.startsWith("ID3")) {
        if (header.size() != 10) return std::unexpected(Error::Malformed);
        version = byte(header[3]);
        if ((version != 3 && version != 4) || header[4] != 0 || header[5] != 0)
            return std::unexpected(Error::Unsupported);
        const auto length = syncsafe(QByteArrayView(header).sliced(6));
        if (!length) return std::unexpected(Error::Malformed);
        if (*length > maxHeaderBytes) return std::unexpected(Error::TooLarge);
        if (!file.seek(10)) return std::unexpected(Error::Io);
        originalFrames = file.read(*length);
        if (originalFrames.size() != *length) return std::unexpected(Error::Malformed);
        QByteArrayView input(originalFrames);
        qsizetype ratingBytes = 0;
        while (!input.empty() && input.front() != '\0') {
            const auto frame = take(input, 10);
            if (frame.isNull()) return std::unexpected(Error::Malformed);
            const auto id = frame.first(4);
            if (!std::ranges::all_of(id, [](char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }))
                return std::unexpected(Error::Malformed);
            const auto sizeBytes = frame.sliced(4, 4);
            const auto size = version == 4 ? syncsafe(sizeBytes) : std::optional(big32(sizeBytes));
            if (!size) return std::unexpected(Error::Malformed);
            const auto data = take(input, *size);
            if (data.isNull()) return std::unexpected(Error::Malformed);
            if (id == "TXXX") {
                if (frame[8] != 0 || frame[9] != 0) return std::unexpected(Error::Unsupported);
                const auto interpreted = id3Rating(data, result.fields, ratingBytes);
                if (!interpreted) return std::unexpected(interpreted.error());
                if (*interpreted) continue;
            }
            if (rawWitness) {
                fixedAudioOffset |= !offsetIndependentFrame(id);
                others.append(frame).append(data);
            }
        }
        if (!std::ranges::all_of(input, [](char c) { return c == '\0'; }))
            return std::unexpected(Error::Malformed);
        if (rawWitness) result.original = header + originalFrames;
    } else {
        if (header.size() < 2 || byte(header[0]) != 255 || (byte(header[1]) & 224u) != 224u)
            return std::unexpected(Error::Unsupported);
        if (rawWitness) return std::unexpected(Error::Unsupported);
        return result;
    }
    if (rawWitness) {
        result.preserved = header.first(6);
        appendBig32(result.preserved, fixedAudioOffset ? static_cast<quint32>(originalFrames.size()) : 0);
        result.preserved.append(others);
    }
    if (desired) {
        const auto append = [version, &others](const auto &field, QByteArrayView key) {
            if (!field) return;
            for (const auto &value : *field) {
                QByteArray data(1, '\0'); // ISO-8859-1, for the ASCII key and exact numeral
                data.append(key).append('\0').append(value.data(), static_cast<qsizetype>(value.size())).append('\0');
                others.append("TXXX");
                const auto size = static_cast<quint32>(data.size());
                if (version == 4) appendSyncsafe(others, size);
                else appendBig32(others, size);
                others.append(2, '\0').append(data);
            }
        };
        append(desired->rating, "RATING");
        append(desired->fmps, "FMPS_RATING");
        if (fixedAudioOffset && others.size() > originalFrames.size()) return std::unexpected(Error::Unsupported);
        if (others.size() > maxHeaderBytes) return std::unexpected(Error::TooLarge);
        result.replacement = header.first(6);
        // Retain available ID3 padding so small edits keep the audio offset.
        others.resize(std::max(others.size(), originalFrames.size()), '\0');
        appendSyncsafe(result.replacement, static_cast<quint32>(others.size()));
        result.replacement.append(others);
    }
    return result;
}

constexpr auto oggCrcTable = [] {
    std::array<quint32, 256> table{};
    for (quint32 i = 0; i < table.size(); ++i) {
        quint32 entry = i << 24;
        for (int bit = 0; bit < 8; ++bit)
            entry = (entry << 1) ^ ((entry & 0x80000000u) ? 0x04c11db7u : 0);
        table[i] = entry;
    }
    return table;
}();

quint32 oggCrc(QByteArrayView page)
{
    quint32 crc = 0;
    for (qsizetype i = 0; i < page.size(); ++i) {
        const auto octet = i >= 22 && i < 26 ? 0 : byte(page[i]);
        crc = (crc << 8) ^ oggCrcTable[(crc >> 24) ^ octet];
    }
    return crc;
}

struct OggPage {
    QByteArray bytes;
    qsizetype segments;
    quint32 serial, number;
    uint flags;

    QByteArrayView lacing() const { return QByteArrayView(bytes).sliced(27, segments); }
    QByteArrayView body() const { return QByteArrayView(bytes).sliced(27 + segments); }
};

std::expected<OggPage, Error> readPage(RawFdReader &file)
{
    auto bytes = file.read(27);
    if (bytes.size() != 27 || !bytes.startsWith("OggS") || bytes[4] != 0)
        return std::unexpected(Error::Malformed);
    const auto segments = byte(bytes[26]);
    const auto lacing = file.read(segments);
    if (lacing.size() != segments) return std::unexpected(Error::Malformed);
    qsizetype payload = 0;
    for (auto octet : lacing) payload += byte(octet);
    bytes.append(lacing).append(file.read(payload));
    if (bytes.size() != 27 + segments + payload || oggCrc(bytes) != little32(QByteArrayView(bytes).sliced(22, 4)))
        return std::unexpected(Error::Malformed);
    const auto serial = little32(QByteArrayView(bytes).sliced(14, 4));
    const auto number = little32(QByteArrayView(bytes).sliced(18, 4));
    const auto flags = byte(bytes[5]);
    return OggPage{std::move(bytes), segments, serial, number, flags};
}

bool singlePacketPrefix(const OggPage &page)
{
    return page.segments > 0
        && std::ranges::all_of(page.lacing().chopped(1), [](char c) { return byte(c) == 255; });
}

QByteArray renderTagPage(const OggPage &original, QByteArrayView payload, bool finished)
{
    const auto fullSegments = payload.size() / 255;
    QByteArray page = original.bytes.first(26);
    page.append(static_cast<char>(fullSegments + (finished ? 1 : 0)));
    page.append(fullSegments, static_cast<char>(255));
    if (finished) page.append(static_cast<char>(payload.size() % 255));
    page.append(payload);
    muzaiten::native::writeLe32(page.data() + 22, oggCrc(page));
    return page;
}

std::expected<RatingContainerHeader, Error> opus(RawFdReader &file, bool rawWitness, const FileRatingFields *desired)
{
    const auto head = readPage(file);
    if (!head) return std::unexpected(head.error());
    if (head->flags != 2 || head->number != 0 || !singlePacketPrefix(*head) || byte(head->lacing().back()) == 255
        || !head->body().startsWith("OpusHead") || head->body().size() < 19)
        return std::unexpected(Error::Unsupported);

    RatingContainerHeader result;
    std::vector<OggPage> pages;
    QByteArray packet;
    if (rawWitness) result.original = result.preserved = head->bytes;
    auto number = 1u;
    for (;;) {
        auto tag = readPage(file);
        if (!tag) return std::unexpected(tag.error());
        if (tag->flags != (number == 1 ? 0u : 1u) || tag->serial != head->serial || tag->number != number++
            || !singlePacketPrefix(*tag))
            return std::unexpected(Error::Unsupported);
        const bool finished = byte(tag->lacing().back()) != 255;
        const auto granule = static_cast<qint64>(muzaiten::native::readLe64(tag->bytes.constData() + 6));
        if (granule != (finished ? 0 : -1)) return std::unexpected(Error::Unsupported);
        if (file.pos() > maxHeaderBytes || number > 1024) return std::unexpected(Error::TooLarge);
        packet.append(tag->body());
        if (rawWitness) {
            result.original.append(tag->bytes);
            // Comment length can change the segment count and checksum.
            result.preserved.append(QByteArrayView(tag->bytes).first(22));
        }
        if (desired) pages.push_back(std::move(*tag));
        if (finished) break;
    }
    if (!packet.startsWith("OpusTags")) return std::unexpected(Error::Unsupported);
    const auto parsed = comments(QByteArrayView(packet).sliced(8), result.fields, rawWitness, desired, true);
    if (!parsed) return std::unexpected(parsed.error());
    result.ogg = RatingContainerHeader::OggTail{head->serial, number};
    if (rawWitness) result.preserved.append(parsed->preserved);
    if (desired) {
        const auto edited = QByteArrayLiteral("OpusTags") + parsed->replacement;
        QByteArrayView remainder(edited);
        result.replacement = head->bytes;
        // Keep the existing page numbers and granule positions. Only the
        // final comment page may change its size.
        for (const auto &page : pages) {
            const bool finished = &page == &pages.back();
            const auto part = finished ? remainder : take(remainder, page.body().size());
            if (part.isNull() || (finished && part.size() / 255 >= 255))
                return std::unexpected(Error::Unsupported);
            result.replacement.append(renderTagPage(page, part, finished));
        }
    }
    return result;
}

}

std::expected<RatingContainerHeader, RatingLayoutError> readRatingContainer(RawFdReader &file, QStringView extension,
    bool rawWitness, const FileRatingFields *replacement)
{
    if (extension == u"flac") return flac(file, rawWitness, replacement);
    if (extension == u"mp3") return mp3(file, rawWitness, replacement);
    if (extension == u"opus" || extension == u"ogg" || extension == u"oga") return opus(file, rawWitness, replacement);
    return std::unexpected(Error::Unsupported);
}

bool coversOggFile(const RawFdReader &file, const RatingContainerHeader::OggTail &tail)
{
    constexpr unsigned maxPages = 8192;
    constexpr unsigned fixedHeader = 27;
    std::array<char, fixedHeader + 255> bytes;
    const auto size = file.size();
    auto offset = file.pos();
    auto number = tail.nextPage;
    bool continued = false;
    for (unsigned i = 0; i < maxPages; ++i) {
        const auto read = pread(file.handle(), bytes.data(), bytes.size(), offset);
        if (read < fixedHeader) return false;
        const QByteArrayView page(bytes.data(), read);
        const auto flags = byte(page[5]);
        const auto segments = byte(page[26]);
        if (!page.startsWith("OggS") || page[4] != 0 || (flags & ~5u) != 0
            || static_cast<bool>(flags & 1u) != continued || segments == 0 || read < fixedHeader + segments
            || little32(page.sliced(14, 4)) != tail.serial || little32(page.sliced(18, 4)) != number++)
            return false;
        const auto lacing = page.sliced(fixedHeader, segments);
        qsizetype body = 0;
        for (auto octet : lacing) body += byte(octet);
        const auto span = fixedHeader + segments + body;
        if (span > size - offset) return false;
        offset += span;
        continued = byte(lacing.back()) == 255;
        if ((flags & 4u) != 0) return offset == size && !continued;
        if (offset == size) return false;
    }
    return false;
}

std::expected<void, RatingLayoutError> streamRatingTail(RawFdReader &file, const RatingContainerHeader &header,
    Sha256Stream &whole, Sha256Stream &preserved, int outputFd)
{
    const auto consume = [&](QByteArrayView bytes) {
        whole.addData(bytes);
        preserved.addData(bytes);
        return outputFd < 0 || writeAllFd(outputFd, bytes);
    };
    if (header.ogg) {
        auto pageNumber = header.ogg->nextPage;
        bool continued = false;
        while (!file.atEnd()) {
            const auto page = readPage(file);
            if (!page) return std::unexpected(page.error());
            if (page->serial != header.ogg->serial || page->number != pageNumber++ || page->segments == 0
                || (page->flags & ~5u) != 0 || static_cast<bool>(page->flags & 1u) != continued)
                return std::unexpected(Error::Unsupported);
            continued = byte(page->lacing().back()) == 255;
            if (!consume(page->bytes)) return std::unexpected(Error::Io);
            if ((page->flags & 4u) != 0)
                return file.atEnd() && !continued ? std::expected<void, Error>{} : std::unexpected(Error::Unsupported);
        }
        return std::unexpected(Error::Malformed);
    }
    std::array<char, 65536> chunk;
    if (file.atEnd()) return std::unexpected(Error::Malformed);
    while (!file.atEnd()) {
        const auto count = file.readInto(chunk.data(), static_cast<qint64>(chunk.size()));
        if (count <= 0 || !consume(QByteArrayView(chunk.data(), static_cast<qsizetype>(count))))
            return std::unexpected(Error::Io);
    }
    return {};
}

}
