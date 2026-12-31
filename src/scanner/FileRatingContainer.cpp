#include "scanner/FileRatingContainer.h"

#include "native/BinaryStream.h"
#include "native/Utf8.h"

#include <sodium/crypto_hash_sha256.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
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
            m_size = static_cast<std::int64_t>(st.st_size);
        } else {
            m_fd = -1;
        }
    }
}

bool RawFdReader::seek(std::int64_t pos) noexcept
{
    if (m_fd < 0 || pos < 0 || pos > m_size) {
        return false;
    }
    m_pos = pos;
    return true;
}

std::int64_t RawFdReader::readInto(char *buffer, std::int64_t maxBytes)
{
    if (m_fd < 0 || maxBytes <= 0 || m_pos >= m_size) {
        return 0;
    }
    const std::int64_t want = std::min(maxBytes, m_size - m_pos);
    std::int64_t total = 0;
    while (total < want) {
        const ssize_t n = ::pread(m_fd, buffer + total, static_cast<std::size_t>(want - total),
                                  static_cast<off_t>(m_pos + total));
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) break;
        total += static_cast<std::int64_t>(n);
    }
    m_pos += total;
    return total;
}

std::string RawFdReader::read(std::int64_t maxBytes)
{
    if (m_fd < 0 || maxBytes <= 0 || m_pos >= m_size) {
        return {};
    }
    const std::int64_t want = std::min(maxBytes, m_size - m_pos);
    std::string out(static_cast<std::size_t>(want), '\0');
    const std::int64_t got = readInto(out.data(), want);
    if (got <= 0) {
        return {};
    }
    out.resize(static_cast<std::size_t>(got));
    return out;
}

std::string RawFdReader::peek(std::int64_t maxBytes) const
{
    if (m_fd < 0 || maxBytes <= 0 || m_pos >= m_size) {
        return {};
    }
    const std::int64_t want = std::min(maxBytes, m_size - m_pos);
    std::string out(static_cast<std::size_t>(want), '\0');
    std::int64_t total = 0;
    while (total < want) {
        const ssize_t n = ::pread(m_fd, out.data() + total, static_cast<std::size_t>(want - total),
                                  static_cast<off_t>(m_pos + total));
        if (n < 0) {
            if (errno == EINTR) continue;
            return {};
        }
        if (n == 0) break;
        total += static_cast<std::int64_t>(n);
    }
    out.resize(static_cast<std::size_t>(total));
    return out;
}

Sha256Stream::Sha256Stream()
{
    ::crypto_hash_sha256_init(reinterpret_cast<crypto_hash_sha256_state *>(m_state.data()));
}

void Sha256Stream::addData(std::string_view data)
{
    if (data.empty()) {
        return;
    }
    ::crypto_hash_sha256_update(
        reinterpret_cast<crypto_hash_sha256_state *>(m_state.data()),
        reinterpret_cast<const unsigned char *>(data.data()),
        static_cast<unsigned long long>(data.size()));
}

std::string Sha256Stream::result()
{
    std::string out(crypto_hash_sha256_BYTES, '\0');
    crypto_hash_sha256_state copy = *reinterpret_cast<const crypto_hash_sha256_state *>(m_state.data());
    ::crypto_hash_sha256_final(&copy, reinterpret_cast<unsigned char *>(out.data()));
    return out;
}

namespace {

bool writeAllFd(int fd, std::string_view bytes)
{
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const ssize_t n = ::write(fd, bytes.data() + offset, bytes.size() - offset);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        offset += static_cast<std::size_t>(n);
    }
    return true;
}

using Error = RatingLayoutError;
constexpr std::size_t maxHeaderBytes = 16 * 1024 * 1024;
constexpr std::size_t maxRatingTextBytes = 256 * 1024;
constexpr std::size_t maxCommentFields = 65536;

std::uint32_t little32(std::string_view data) { return muzaiten::native::readLe32(data.data()); }
std::uint32_t big32(std::string_view data) { return muzaiten::native::readBe32(data.data()); }

void appendLittle32(std::string &out, std::uint32_t value)
{
    std::array<char, 4> bytes;
    muzaiten::native::writeLe32(bytes.data(), value);
    out.append(bytes.data(), bytes.size());
}

void appendBig32(std::string &out, std::uint32_t value)
{
    std::array<char, 4> bytes;
    muzaiten::native::writeBe32(bytes.data(), value);
    out.append(bytes.data(), bytes.size());
}

std::optional<std::string> decodeStrictUtf8(std::string_view text)
{
    if (!muzaiten::native::isValidUtf8(text)) {
        return {};
    }
    return std::string(text);
}

std::optional<std::string> decodeStrictUtf16(std::string_view text, bool littleEndian)
{
    if (text.size() % 2 != 0) {
        return {};
    }
    const std::size_t count = text.size() / 2;
    std::u16string units;
    units.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const std::uint16_t u = littleEndian
            ? muzaiten::native::readLe16(text.data() + i * 2)
            : muzaiten::native::readBe16(text.data() + i * 2);
        units.push_back(static_cast<char16_t>(u));
    }
    for (std::size_t i = 0; i < units.size(); ++i) {
        const std::uint16_t u = static_cast<std::uint16_t>(units[i]);
        if (u >= 0xD800u && u <= 0xDBFFu) {
            if (i + 1 >= units.size()) return {};
            const std::uint16_t low = static_cast<std::uint16_t>(units[++i]);
            if (low < 0xDC00u || low > 0xDFFFu) return {};
        } else if (u >= 0xDC00u && u <= 0xDFFFu) {
            return {};
        }
    }
    return muzaiten::native::utf16ToUtf8(units);
}

std::string decodeLatin1(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        muzaiten::native::appendUtf8(out, static_cast<char32_t>(static_cast<unsigned char>(c)));
    }
    return out;
}

unsigned int byte(char value) { return static_cast<unsigned char>(value); }

std::optional<std::string_view> take(std::string_view &input, std::size_t size)
{
    if (size > input.size())
        return {};
    const auto prefix = input.substr(0, size);
    input.remove_prefix(size);
    return prefix;
}

std::optional<std::string_view> takeLengthPrefixed(std::string_view &input)
{
    const auto length = take(input, 4);
    if (!length) return {};
    return take(input, little32(*length));
}

void appendLengthPrefixed(std::string &out, std::string_view value)
{
    appendLittle32(out, static_cast<std::uint32_t>(value.size()));
    out.append(value);
}

std::optional<std::vector<std::string>> *ratingField(FileRatingFields &fields, std::string_view key)
{
    if (muzaiten::native::equalsIgnoreCaseAscii(key, "RATING")) return &fields.rating;
    if (muzaiten::native::equalsIgnoreCaseAscii(key, "FMPS_RATING")) return &fields.fmps;
    return nullptr;
}

void addValue(std::optional<std::vector<std::string>> &field, std::string value)
{
    if (!field) field.emplace();
    field->push_back(std::move(value));
}

struct Comments {
    std::string preserved, replacement;
};

std::expected<Comments, Error> comments(std::string_view input, FileRatingFields &fields,
    bool rawWitness, const FileRatingFields *desired, bool trailingAllowed)
{
    Comments result;
    const auto vendor = takeLengthPrefixed(input);
    const auto count = take(input, 4);
    if (!vendor || !count) return std::unexpected(Error::Malformed);
    const auto length = little32(*count);
    if (length > maxCommentFields) return std::unexpected(Error::TooLarge);
    std::string others;
    std::uint32_t otherCount = 0;
    std::size_t ratingBytes = 0;
    for (std::uint32_t i = 0; i < length; ++i) {
        const auto entry = takeLengthPrefixed(input);
        if (!entry) return std::unexpected(Error::Malformed);
        const auto eq = entry->find('=');
        if (eq == std::string_view::npos) return std::unexpected(Error::Malformed);
        if (auto *field = ratingField(fields, entry->substr(0, eq))) {
            const auto text = entry->substr(eq + 1);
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
    if (!trailingAllowed && !input.empty()) return std::unexpected(Error::Malformed);
    if (!rawWitness) return result;
    appendLengthPrefixed(result.preserved, *vendor);
    appendLittle32(result.preserved, otherCount);
    result.preserved.append(others);
    result.preserved.append(input);
    if (desired) {
        appendLengthPrefixed(result.replacement, *vendor);
        const auto numberOfValues = [](const auto &field) { return field ? static_cast<std::uint32_t>(field->size()) : 0u; };
        appendLittle32(result.replacement, otherCount + numberOfValues(desired->rating) + numberOfValues(desired->fmps));
        result.replacement.append(others);
        const auto append = [&](const auto &field, std::string_view key) {
            if (!field) return;
            for (const auto &value : *field) {
                std::string entry(key);
                entry.push_back('=');
                entry.append(value);
                appendLengthPrefixed(result.replacement, entry);
            }
        };
        append(desired->rating, "RATING");
        append(desired->fmps, "FMPS_RATING");
        result.replacement.append(input);
    }
    return result;
}

void appendFlacBlock(std::string &out, unsigned int typeAndLast, std::string_view bytes)
{
    appendBig32(out, (typeAndLast << 24) | static_cast<std::uint32_t>(bytes.size()));
    out.append(bytes);
}

std::optional<std::uint32_t> syncsafe(std::string_view field)
{
    std::uint32_t result = 0;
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
        if (rawWitness || desired || !magic.starts_with("ID3"))
            return std::unexpected(Error::Unsupported);
        const auto rest = file.read(6);
        if (rest.size() != 6) return std::unexpected(Error::Malformed);
        const unsigned int versionMajor = byte(magic[3]);
        const unsigned int versionMinor = byte(rest[0]);
        const unsigned int flags = byte(rest[1]);
        const auto sizeBytes = std::string_view(rest).substr(2, 4);
        const auto bodySize = syncsafe(sizeBytes);
        if (versionMajor < 2u || versionMajor > 4u || versionMinor == 0xffu || !bodySize)
            return std::unexpected(Error::Malformed);
        const unsigned int reservedFlags = versionMajor == 2u ? 0x3fu : versionMajor == 3u ? 0x1fu : 0x0fu;
        if ((flags & reservedFlags) != 0)
            return std::unexpected(Error::Malformed);
        const bool hasFooter = versionMajor == 4u && (flags & 0x10u) != 0;
        const std::int64_t footerOffset = 10 + static_cast<std::int64_t>(*bodySize);
        const std::int64_t id3Size = footerOffset + (hasFooter ? 10 : 0);
        if (static_cast<std::size_t>(id3Size) + 4 > maxHeaderBytes) return std::unexpected(Error::TooLarge);
        if (id3Size + 4 > file.size()) return std::unexpected(Error::Malformed);
        if (hasFooter) {
            if (!file.seek(footerOffset)) return std::unexpected(Error::Io);
            const auto footer = file.read(10);
            if (footer.size() != 10) return std::unexpected(Error::Malformed);
            if (!footer.starts_with("3DI")
                || byte(footer[3]) != versionMajor
                || byte(footer[4]) != versionMinor
                || byte(footer[5]) != flags
                || std::string_view(footer).substr(6, 4) != sizeBytes)
                return std::unexpected(Error::Malformed);
        } else if (!file.seek(id3Size)) {
            return std::unexpected(Error::Io);
        }
        if (file.read(4) != "fLaC") return std::unexpected(Error::Unsupported);
    }
    RatingContainerHeader result;
    if (rawWitness) result.original = result.preserved = "fLaC";
    if (desired) result.replacement = "fLaC";
    bool first = true, hasComments = false, last = false;
    for (int block = 0; !last; ++block) {
        const auto header = file.read(4);
        if (header.size() != 4) return std::unexpected(Error::Malformed);
        const unsigned int typeAndLast = byte(header[0]), type = typeAndLast & 127u;
        const auto length = big32(header) & 0xffffffu;
        if (file.pos() + static_cast<std::int64_t>(length) > file.size()) return std::unexpected(Error::Malformed);
        if (block > 1024 || static_cast<std::size_t>(file.pos()) + length > maxHeaderBytes) return std::unexpected(Error::TooLarge);
        if (type == 127 || (first && (type != 0 || length != 34)) || (!first && type == 0))
            return std::unexpected(Error::Malformed);
        first = false;
        last = (typeAndLast & 128u) != 0;
        if (type != 4 && !rawWitness) {
            if (!file.seek(file.pos() + static_cast<std::int64_t>(length))) return std::unexpected(Error::Io);
            continue;
        }
        const auto data = file.read(static_cast<std::int64_t>(length));
        if (data.size() != length) return std::unexpected(Error::Io);
        if (rawWitness) {
            result.original.append(header);
            result.original.append(data);
        }
        if (type != 4) {
            if (rawWitness) {
                result.preserved.append(header);
                result.preserved.append(data);
            }
            if (desired) {
                result.replacement.append(header);
                result.replacement.append(data);
            }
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

void appendSyncsafe(std::string &out, std::uint32_t value)
{
    for (const auto shift : {21, 14, 7, 0})
        out.push_back(static_cast<char>((value >> shift) & 127u));
}

enum class Id3Utf16Endian { Unspecified, Little, Big };

std::optional<std::string> decodeId3(std::string_view text, unsigned int encoding, Id3Utf16Endian &endian)
{
    if (encoding == 0) return decodeLatin1(text);
    if (encoding == 1) {
        if (text.starts_with(std::string_view("\xff\xfe", 2))) {
            endian = Id3Utf16Endian::Little;
            text.remove_prefix(2);
        } else if (text.starts_with(std::string_view("\xfe\xff", 2))) {
            endian = Id3Utf16Endian::Big;
            text.remove_prefix(2);
        }
        if (endian == Id3Utf16Endian::Unspecified) {
            if (!text.empty()) return {};
            return std::string();
        }
        return decodeStrictUtf16(text, endian == Id3Utf16Endian::Little);
    }
    if (encoding == 2) {
        return decodeStrictUtf16(text, false);
    }
    return decodeStrictUtf8(text);
}

std::expected<bool, Error> id3Rating(std::string_view payload, FileRatingFields &fields, std::size_t &ratingBytes)
{
    if (payload.empty() || byte(payload.front()) > 3) return std::unexpected(Error::Unsupported);
    const auto encoding = byte(payload.front());
    const std::size_t unit = encoding == 1 || encoding == 2 ? 2 : 1;
    payload.remove_prefix(1);
    if (payload.size() % unit != 0) return std::unexpected(Error::Malformed);
    const auto separator = [unit](std::string_view text) {
        for (std::size_t i = 0; i < text.size(); i += unit) {
            if (text[i] == '\0' && (unit == 1 || text[i + 1] == '\0')) return i;
        }
        return text.size();
    };
    auto endian = Id3Utf16Endian::Unspecified;
    const auto endDescription = separator(payload);
    const auto desc = decodeId3(payload.substr(0, endDescription), encoding, endian);
    if (!desc) return std::unexpected(Error::Unsupported);
    const std::string &key = *desc;
    auto *field = ratingField(fields, key);
    if (!field) {
        const auto alias = key.find("::");
        if (alias != std::string::npos && ratingField(fields, std::string_view(key).substr(alias + 2)))
            return std::unexpected(Error::Unsupported);
        return false;
    }
    // A description with no value is still a present, invalid property.
    if (!*field) field->emplace();
    if (endDescription == payload.size()) return true;
    payload.remove_prefix(endDescription + unit);
    ratingBytes += payload.size();
    if (ratingBytes > maxRatingTextBytes) return std::unexpected(Error::TooLarge);
    for (;;) {
        const auto end = separator(payload);
        auto value = decodeId3(payload.substr(0, end), encoding, endian);
        if (!value) return std::unexpected(Error::Unsupported);
        addValue(*field, std::move(*value));
        if (end == payload.size()) break;
        payload.remove_prefix(end + unit);
        // ID3 text producers can terminate the last field. Interior nulls
        // still delimit values, including a real empty field.
        if (payload.empty()) break;
    }
    return true;
}

// Chapter, seek, index and buffer frames can address bytes from the start of
// the file. Those, private frames and unknown ones keep the original audio
// offset. The frames below hold no position in the file.
bool offsetIndependentFrame(std::string_view id)
{
    constexpr std::array<std::string_view, 24> frames{"APIC", "COMM", "COMR", "EQU2", "EQUA", "ETCO", "GRP1", "IPLS",
        "MCDI", "MVIN", "MVNM", "OWNE", "PCNT", "PCST", "POPM", "POSS", "RVA2", "RVAD", "RVRB", "SYLT", "SYTC", "UFID",
        "USER", "USLT"};
    return id.starts_with('T') || id.starts_with('W') || std::ranges::binary_search(frames, id);
}

std::expected<RatingContainerHeader, Error> mp3(RawFdReader &file, bool rawWitness, const FileRatingFields *desired)
{
    RatingContainerHeader result;
    std::string header = file.peek(10);
    std::string originalFrames, others;
    bool fixedAudioOffset = false;
    unsigned int version = 0;
    if (header.starts_with("ID3")) {
        if (header.size() != 10) return std::unexpected(Error::Malformed);
        version = byte(header[3]);
        if ((version != 3 && version != 4) || header[4] != 0 || header[5] != 0)
            return std::unexpected(Error::Unsupported);
        const auto length = syncsafe(std::string_view(header).substr(6));
        if (!length) return std::unexpected(Error::Malformed);
        if (*length > maxHeaderBytes) return std::unexpected(Error::TooLarge);
        if (!file.seek(10)) return std::unexpected(Error::Io);
        originalFrames = file.read(static_cast<std::int64_t>(*length));
        if (originalFrames.size() != *length) return std::unexpected(Error::Malformed);
        std::string_view input(originalFrames);
        std::size_t ratingBytes = 0;
        while (!input.empty() && input.front() != '\0') {
            const auto frame = take(input, 10);
            if (!frame) return std::unexpected(Error::Malformed);
            const auto id = frame->substr(0, 4);
            if (!std::ranges::all_of(id, [](char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }))
                return std::unexpected(Error::Malformed);
            const auto sizeBytes = frame->substr(4, 4);
            const auto size = version == 4 ? syncsafe(sizeBytes) : std::optional(big32(sizeBytes));
            if (!size) return std::unexpected(Error::Malformed);
            const auto data = take(input, *size);
            if (!data) return std::unexpected(Error::Malformed);
            if (id == "TXXX") {
                if ((*frame)[8] != 0 || (*frame)[9] != 0) return std::unexpected(Error::Unsupported);
                const auto interpreted = id3Rating(*data, result.fields, ratingBytes);
                if (!interpreted) return std::unexpected(interpreted.error());
                if (*interpreted) continue;
            }
            if (rawWitness) {
                fixedAudioOffset |= !offsetIndependentFrame(id);
                others.append(*frame);
                others.append(*data);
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
        result.preserved = header.substr(0, 6);
        appendBig32(result.preserved, fixedAudioOffset ? static_cast<std::uint32_t>(originalFrames.size()) : 0);
        result.preserved.append(others);
    }
    if (desired) {
        const auto append = [version, &others](const auto &field, std::string_view key) {
            if (!field) return;
            for (const auto &value : *field) {
                std::string data(1, '\0'); // ISO-8859-1, for the ASCII key and exact numeral
                data.append(key);
                data.push_back('\0');
                data.append(value);
                data.push_back('\0');
                others.append("TXXX");
                const auto size = static_cast<std::uint32_t>(data.size());
                if (version == 4) appendSyncsafe(others, size);
                else appendBig32(others, size);
                others.append(2, '\0');
                others.append(data);
            }
        };
        append(desired->rating, "RATING");
        append(desired->fmps, "FMPS_RATING");
        if (fixedAudioOffset && others.size() > originalFrames.size()) return std::unexpected(Error::Unsupported);
        if (others.size() > maxHeaderBytes) return std::unexpected(Error::TooLarge);
        result.replacement = header.substr(0, 6);
        // Retain available ID3 padding so small edits keep the audio offset.
        others.resize(std::max(others.size(), originalFrames.size()), '\0');
        appendSyncsafe(result.replacement, static_cast<std::uint32_t>(others.size()));
        result.replacement.append(others);
    }
    return result;
}

constexpr auto oggCrcTable = [] {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < table.size(); ++i) {
        std::uint32_t entry = i << 24;
        for (int bit = 0; bit < 8; ++bit)
            entry = (entry << 1) ^ ((entry & 0x80000000u) ? 0x04c11db7u : 0);
        table[i] = entry;
    }
    return table;
}();

std::uint32_t oggCrc(std::string_view page)
{
    std::uint32_t crc = 0;
    for (std::size_t i = 0; i < page.size(); ++i) {
        const auto octet = i >= 22 && i < 26 ? 0u : byte(page[i]);
        crc = (crc << 8) ^ oggCrcTable[(crc >> 24) ^ octet];
    }
    return crc;
}

struct OggPage {
    std::string bytes;
    std::size_t segments;
    std::uint32_t serial, number;
    unsigned int flags;

    std::string_view lacing() const { return std::string_view(bytes).substr(27, segments); }
    std::string_view body() const { return std::string_view(bytes).substr(27 + segments); }
};

std::expected<OggPage, Error> readPage(RawFdReader &file)
{
    auto bytes = file.read(27);
    if (bytes.size() != 27 || !bytes.starts_with("OggS") || bytes[4] != 0)
        return std::unexpected(Error::Malformed);
    const auto segments = byte(bytes[26]);
    const auto lacing = file.read(static_cast<std::int64_t>(segments));
    if (lacing.size() != segments) return std::unexpected(Error::Malformed);
    std::size_t payload = 0;
    for (auto octet : lacing) payload += byte(octet);
    bytes.append(lacing);
    bytes.append(file.read(static_cast<std::int64_t>(payload)));
    if (bytes.size() != 27 + segments + payload || oggCrc(bytes) != little32(std::string_view(bytes).substr(22, 4)))
        return std::unexpected(Error::Malformed);
    const auto serial = little32(std::string_view(bytes).substr(14, 4));
    const auto number = little32(std::string_view(bytes).substr(18, 4));
    const auto flags = byte(bytes[5]);
    return OggPage{std::move(bytes), segments, serial, number, flags};
}

bool singlePacketPrefix(const OggPage &page)
{
    return page.segments > 0
        && std::ranges::all_of(page.lacing().substr(0, page.segments - 1), [](char c) { return byte(c) == 255; });
}

std::string renderTagPage(const OggPage &original, std::string_view payload, bool finished)
{
    const auto fullSegments = payload.size() / 255;
    std::string page = original.bytes.substr(0, 26);
    page.push_back(static_cast<char>(fullSegments + (finished ? 1 : 0)));
    page.append(fullSegments, static_cast<char>(255));
    if (finished) page.push_back(static_cast<char>(payload.size() % 255));
    page.append(payload);
    muzaiten::native::writeLe32(page.data() + 22, oggCrc(page));
    return page;
}

std::expected<RatingContainerHeader, Error> opus(RawFdReader &file, const OggPage &head, bool rawWitness,
    const FileRatingFields *desired)
{
    if (head.body().size() < 19) return std::unexpected(Error::Unsupported);

    RatingContainerHeader result;
    std::vector<OggPage> pages;
    std::string packet;
    if (rawWitness) result.original = result.preserved = head.bytes;
    auto number = 1u;
    for (;;) {
        auto tag = readPage(file);
        if (!tag) return std::unexpected(tag.error());
        if (tag->flags != (number == 1 ? 0u : 1u) || tag->serial != head.serial || tag->number != number++
            || !singlePacketPrefix(*tag))
            return std::unexpected(Error::Unsupported);
        const bool finished = byte(tag->lacing().back()) != 255;
        const auto granule = static_cast<std::int64_t>(muzaiten::native::readLe64(tag->bytes.data() + 6));
        if (granule != (finished ? 0 : -1)) return std::unexpected(Error::Unsupported);
        if (static_cast<std::size_t>(file.pos()) > maxHeaderBytes || number > 1024) return std::unexpected(Error::TooLarge);
        packet.append(tag->body());
        if (rawWitness) {
            result.original.append(tag->bytes);
            // Comment length can change the segment count and checksum.
            result.preserved.append(std::string_view(tag->bytes).substr(0, 22));
        }
        if (desired) pages.push_back(std::move(*tag));
        if (finished) break;
    }
    if (!packet.starts_with("OpusTags")) return std::unexpected(Error::Unsupported);
    const auto parsed = comments(std::string_view(packet).substr(8), result.fields, rawWitness, desired, true);
    if (!parsed) return std::unexpected(parsed.error());
    result.ogg = RatingContainerHeader::OggTail{head.serial, number};
    if (rawWitness) result.preserved.append(parsed->preserved);
    if (desired) {
        const std::string edited = "OpusTags" + parsed->replacement;
        std::string_view remainder(edited);
        result.replacement = head.bytes;
        // Keep the existing page numbers and granule positions. Only the
        // final comment page may change its size.
        for (const auto &page : pages) {
            const bool finished = &page == &pages.back();
            const auto part = finished ? std::optional(remainder) : take(remainder, page.body().size());
            if (!part || (finished && part->size() / 255 >= 255))
                return std::unexpected(Error::Unsupported);
            result.replacement.append(renderTagPage(page, *part, finished));
        }
    }
    return result;
}

struct LacedPackets {
    std::string lacing, bytes;

    void add(std::string_view packet)
    {
        lacing.append(packet.size() / 255, static_cast<char>(255));
        lacing.push_back(static_cast<char>(packet.size() % 255));
        bytes.append(packet);
    }
};

// Lay the packets out over as many pages as before, so every later page keeps
// its number. A page keeps its number of segments while the rest still fits.
std::expected<std::string, Error> renderHeaderPages(const std::vector<OggPage> &original, const LacedPackets &packets)
{
    std::string_view lacing(packets.lacing), bytes(packets.bytes);
    std::string result;
    bool continued = false;
    for (std::size_t i = 0; i < original.size(); ++i) {
        const auto after = original.size() - i - 1;
        if (lacing.size() < after + 1 || lacing.size() > (after + 1) * 255) return std::unexpected(Error::Unsupported);
        const auto least = lacing.size() > after * 255 ? lacing.size() - after * 255 : 1;
        const auto most = std::min<std::size_t>(255, lacing.size() - after);
        const auto segments = after == 0 ? lacing.size() : std::clamp(original[i].segments, least, most);
        const auto laced = *take(lacing, segments);
        const bool finishes = std::ranges::any_of(laced, [](char c) { return byte(c) != 255; });
        std::size_t payload = 0;
        for (auto octet : laced) payload += byte(octet);

        std::string page = original[i].bytes.substr(0, 26);
        page[5] = continued ? 1 : 0;
        muzaiten::native::writeLe64(page.data() + 6, finishes ? 0 : ~std::uint64_t{0});
        page.push_back(static_cast<char>(segments));
        page.append(laced);
        page.append(*take(bytes, payload));
        muzaiten::native::writeLe32(page.data() + 22, oggCrc(page));
        result.append(page);
        continued = byte(laced.back()) == 255;
    }
    return result;
}

std::expected<RatingContainerHeader, Error> vorbis(RawFdReader &file, const OggPage &head, bool rawWitness,
    const FileRatingFields *desired)
{
    if (head.body().size() != 30) return std::unexpected(Error::Unsupported);

    RatingContainerHeader result;
    std::vector<OggPage> pages;
    // The comment and setup packets share pages. Audio starts on a new page.
    std::array<std::string, 2> packets;
    std::size_t packet = 0;
    auto number = 1u;
    bool continued = false;
    if (rawWitness) result.original = result.preserved = head.bytes;
    while (packet < packets.size()) {
        auto page = readPage(file);
        if (!page) return std::unexpected(page.error());
        if (page->flags != (continued ? 1u : 0u) || page->serial != head.serial || page->number != number++
            || page->segments == 0)
            return std::unexpected(Error::Unsupported);
        if (static_cast<std::size_t>(file.pos()) > maxHeaderBytes || number > 1024) return std::unexpected(Error::TooLarge);
        auto body = page->body();
        bool finishes = false;
        for (const auto octet : page->lacing()) {
            if (packet == packets.size()) return std::unexpected(Error::Unsupported);
            packets[packet].append(*take(body, byte(octet)));
            continued = byte(octet) == 255;
            finishes |= !continued;
            if (!continued) ++packet;
        }
        // Some writers leave 0 on a page where no packet ends.
        const auto granule = static_cast<std::int64_t>(muzaiten::native::readLe64(page->bytes.data() + 6));
        if (granule != 0 && (finishes || granule != -1)) return std::unexpected(Error::Unsupported);
        if (rawWitness) result.original.append(page->bytes);
        if (desired) pages.push_back(std::move(*page));
    }
    const auto &[comment, setup] = packets;
    if (!comment.starts_with("\3vorbis") || !setup.starts_with("\5vorbis")) return std::unexpected(Error::Unsupported);
    const auto parsed = comments(std::string_view(comment).substr(7), result.fields, rawWitness, desired, true);
    if (!parsed) return std::unexpected(parsed.error());
    result.ogg = RatingContainerHeader::OggTail{head.serial, number};
    if (rawWitness) {
        appendLittle32(result.preserved, number);
        appendLengthPrefixed(result.preserved, parsed->preserved);
        appendLengthPrefixed(result.preserved, setup);
    }
    if (desired) {
        LacedPackets edited;
        edited.add("\3vorbis" + parsed->replacement);
        edited.add(setup);
        const auto rendered = renderHeaderPages(pages, edited);
        if (!rendered) return std::unexpected(rendered.error());
        result.replacement = head.bytes + *rendered;
    }
    return result;
}

std::expected<RatingContainerHeader, Error> ogg(RawFdReader &file, bool rawWitness, const FileRatingFields *desired)
{
    const auto head = readPage(file);
    if (!head) return std::unexpected(head.error());
    if (head->flags != 2 || head->number != 0 || !singlePacketPrefix(*head) || byte(head->lacing().back()) == 255)
        return std::unexpected(Error::Unsupported);
    if (head->body().starts_with("OpusHead")) return opus(file, *head, rawWitness, desired);
    if (head->body().starts_with("\1vorbis")) return vorbis(file, *head, rawWitness, desired);
    return std::unexpected(Error::Unsupported);
}

}

std::expected<RatingContainerHeader, RatingLayoutError> readRatingContainer(RawFdReader &file, std::string_view extension,
    bool rawWitness, const FileRatingFields *replacement)
{
    if (extension == "flac") return flac(file, rawWitness, replacement);
    if (extension == "mp3") return mp3(file, rawWitness, replacement);
    if (extension == "opus" || extension == "ogg" || extension == "oga") return ogg(file, rawWitness, replacement);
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
        if (read < static_cast<ssize_t>(fixedHeader)) return false;
        const std::string_view page(bytes.data(), static_cast<std::size_t>(read));
        const auto flags = byte(page[5]);
        const auto segments = byte(page[26]);
        if (!page.starts_with("OggS") || page[4] != 0 || (flags & ~5u) != 0
            || static_cast<bool>(flags & 1u) != continued || segments == 0
            || static_cast<std::size_t>(read) < fixedHeader + segments
            || little32(page.substr(14, 4)) != tail.serial || little32(page.substr(18, 4)) != number++)
            return false;
        const auto lacing = page.substr(fixedHeader, segments);
        std::size_t body = 0;
        for (auto octet : lacing) body += byte(octet);
        const auto span = static_cast<std::int64_t>(fixedHeader + segments + body);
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
    const auto consume = [&](std::string_view bytes) {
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
        const auto count = file.readInto(chunk.data(), static_cast<std::int64_t>(chunk.size()));
        if (count <= 0 || !consume(std::string_view(chunk.data(), static_cast<std::size_t>(count))))
            return std::unexpected(Error::Io);
    }
    return {};
}

}
