#pragma once

#include "app/AppCore.h"
#include "app/AppPaths.h"
#include "app/StoreGeneration.h"
#include "artwork/ArtworkEncoder.h"
#include "artwork/ArtworkSignerClient.h"
#include "artwork/ArtworkStore.h"
#include "core/MediaRef.h"
#include "core/MetadataBlob.h"
#include "core/Track.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsStore.h"
#include "db/SqlUtil.h"
#include "domain/CoreSql.h"
#include "domain/CoreStore.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionTypes.h"
#include "ipc/IpcPolicy.h"
#include "ipc/IpcSocket.h"
#include "musicdata/Cbor.h"
#include "musicdata/DocumentReader.h"
#include "musicdata/RecordShape.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "playback/PlaybackBackend.h"
#include "player/PlayerCore.h"
#include "projections/CatalogueCompiler.h"
#include "runtime/ObservedPlayback.h"
#include "runtime/ObservedPlaylists.h"
#include "runtime/RuntimeHost.h"
#include "runtime/RuntimeIpcV2.h"
#include "scanner/ArtworkCodec.h"
#include "scanner/ArtworkImage.h"
#include "scrobble/ListenHistoryStore.h"

#include "native_test/NativeSockets.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include <taglib/fileref.h>
#include <taglib/tag.h>
#include <taglib/tpropertymap.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

extern char **environ;

namespace ipc_v2_test {

using muzaiten::native::Json;

inline Json jVal(const Json &obj, std::string_view key)
{
    return muzaiten::native::getValue(obj, key);
}
inline bool jHas(const Json &obj, std::string_view key) noexcept
{
    return muzaiten::native::hasField(obj, key);
}
inline std::string jStr(const Json &obj, std::string_view key, std::string_view def = {})
{
    return muzaiten::native::getString(obj, key, def);
}
inline bool jBool(const Json &obj, std::string_view key, bool def = false) noexcept
{
    return muzaiten::native::getBool(obj, key, def);
}
inline int jInt(const Json &obj, std::string_view key, int def = 0) noexcept
{
    return muzaiten::native::getInt(obj, key, def);
}
inline std::int64_t jInt64(const Json &obj, std::string_view key, std::int64_t def = 0) noexcept
{
    return muzaiten::native::getInt64(obj, key, def);
}
inline double jDouble(const Json &obj, std::string_view key, double def = 0.0) noexcept
{
    return muzaiten::native::getDouble(obj, key, def);
}
inline Json jObj(const Json &obj, std::string_view key)
{
    return muzaiten::native::getObjectOrEmpty(obj, key);
}
inline Json jArr(const Json &obj, std::string_view key)
{
    return muzaiten::native::getArrayOrEmpty(obj, key);
}
inline Json asObj(const Json &v)
{
    return v.is_object() ? v : Json::object();
}
inline Json asArr(const Json &v)
{
    return v.is_array() ? v : Json::array();
}
inline std::string asStr(const Json &v, std::string_view def = {})
{
    return muzaiten::native::getStringOr(v, def);
}
inline bool asBool(const Json &v, bool def = false) noexcept
{
    return muzaiten::native::getBoolOr(v, def);
}
inline int asInt(const Json &v, int def = 0) noexcept
{
    return muzaiten::native::getIntOr(v, def);
}
inline std::int64_t asInt64(const Json &v, std::int64_t def = 0) noexcept
{
    return muzaiten::native::getInt64Or(v, def);
}
inline double asDouble(const Json &v, double def = 0.0) noexcept
{
    return muzaiten::native::getDoubleOr(v, def);
}
inline bool jArrContains(const Json &arr, const Json &needle)
{
    if (!arr.is_array()) return false;
    for (const Json &elem : arr) {
        if (elem == needle) return true;
    }
    return false;
}
inline std::string jDump(const Json &j, int indent = -1)
{
    return muzaiten::native::dumpJson(j, indent);
}
inline Json jParseObj(std::string_view text)
{
    return muzaiten::native::parseJsonObject(text).value_or(Json::object());
}
inline Json jParseArr(std::string_view text)
{
    return muzaiten::native::parseJsonArray(text).value_or(Json::array());
}
inline Json jParse(std::string_view text)
{
    return muzaiten::native::parseJson(text).value_or(Json());
}

inline std::string joinPath(const std::string &dir, std::string_view rel)
{
    return (std::filesystem::path(dir) / std::filesystem::path(rel)).string();
}
inline std::string joinPath(const std::filesystem::path &dir, std::string_view rel)
{
    return (dir / std::filesystem::path(rel)).string();
}
inline bool mkpath(const std::string &path)
{
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    return !ec && std::filesystem::exists(path);
}
inline bool removeFile(const std::string &path)
{
    std::error_code ec;
    return std::filesystem::remove(path, ec);
}
inline bool chmodFile(const std::string &path, mode_t mode)
{
    return ::chmod(path.c_str(), mode) == 0;
}
inline bool copyFileOverwrite(const std::string &from, const std::string &to)
{
    return nt::copyFile(from, to, true);
}

enum FileOpenFlag : unsigned {
    OpenReadOnly = 1u << 0,
    OpenWriteOnly = 1u << 1,
    OpenTruncate = 1u << 2,
    OpenAppend = 1u << 3,
    OpenText = 1u << 4,
    OpenReadWrite = OpenReadOnly | OpenWriteOnly,
};

struct LocalDir {
    std::string dirPath;
    LocalDir() = default;
    explicit LocalDir(std::string p) : dirPath(std::move(p)) {}
    explicit LocalDir(const std::filesystem::path &p) : dirPath(p.string()) {}
    std::string filePath(std::string_view rel) const { return joinPath(dirPath, rel); }
    bool mkpath(std::string_view rel) const
    {
        if (dirPath.empty()) return ipc_v2_test::mkpath(std::string(rel));
        return ipc_v2_test::mkpath(joinPath(dirPath, rel));
    }
    bool exists() const { return nt::fileExists(dirPath); }
    bool exists(std::string_view rel) const { return nt::fileExists(joinPath(dirPath, rel)); }
    std::string path() const { return dirPath; }
};

class LocalFile {
public:
    explicit LocalFile(std::string path) : m_path(std::move(path)) {}
    explicit LocalFile(const std::filesystem::path &path) : m_path(path.string()) {}
    ~LocalFile() { close(); }

    bool open(unsigned flags)
    {
        close();
        std::ios_base::openmode mode = std::ios::binary;
        if (flags & OpenReadOnly) mode |= std::ios::in;
        if (flags & OpenWriteOnly) mode |= std::ios::out;
        if (flags & OpenTruncate) mode |= std::ios::trunc;
        if (flags & OpenAppend) mode |= std::ios::app;
        if ((flags & OpenWriteOnly) && !(flags & OpenReadOnly) && !(flags & OpenAppend)) {
            mode |= std::ios::trunc;
        }
        m_stream.open(m_path, mode);
        return m_stream.is_open();
    }
    void close()
    {
        if (m_stream.is_open()) {
            m_stream.flush();
            m_stream.close();
        }
    }
    void flush()
    {
        if (m_stream.is_open()) m_stream.flush();
    }
    std::int64_t write(const char *data, std::int64_t len)
    {
        if (!m_stream.is_open()) return -1;
        m_stream.write(data, len);
        return m_stream.good() ? len : -1;
    }
    std::int64_t write(std::string_view data)
    {
        return write(data.data(), static_cast<std::int64_t>(data.size()));
    }
    std::string read(std::size_t n)
    {
        if (!m_stream.is_open()) return {};
        std::string buf(n, '\0');
        m_stream.read(buf.data(), static_cast<std::streamsize>(n));
        buf.resize(static_cast<std::size_t>(m_stream.gcount()));
        return buf;
    }
    std::string readAll()
    {
        if (!m_stream.is_open()) return {};
        std::ostringstream ss;
        ss << m_stream.rdbuf();
        return ss.str();
    }
    bool setPermissions(mode_t mode) const { return chmodFile(m_path, mode); }
    std::string fileName() const { return m_path; }
    bool exists() const { return nt::fileExists(m_path); }

private:
    std::string m_path;
    std::fstream m_stream;
};

inline std::int64_t fileSize64(const std::string &path)
{
    return static_cast<std::int64_t>(nt::fileSize(path).value_or(0));
}
inline std::int64_t fileMtimeSecs(const std::string &path)
{
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) return 0;
    return static_cast<std::int64_t>(st.st_mtime);
}
struct EnvValue {
    std::optional<std::string> val;
    bool isNull() const noexcept { return !val.has_value(); }
    bool empty() const noexcept { return !val.has_value() || val->empty(); }
    std::string str() const { return val.value_or(std::string()); }
    const char *c_str() const { return val ? val->c_str() : ""; }
    operator std::string() const { return str(); }
};
inline EnvValue getEnvVal(const char *name)
{
    const char *v = std::getenv(name);
    if (!v) return EnvValue{std::nullopt};
    return EnvValue{std::string(v)};
}
inline std::string envStr(const char *name, std::string_view fallback = {})
{
    const char *v = std::getenv(name);
    return v ? std::string(v) : std::string(fallback);
}
inline bool hasEnv(const char *name)
{
    return std::getenv(name) != nullptr;
}
inline void setEnvStr(const char *name, std::string_view value)
{
    const std::string copy(value);
    ::setenv(name, copy.c_str(), 1);
}
inline void setEnvStr(const char *name, const EnvValue &value)
{
    setEnvStr(name, value.str());
}
inline std::string findExecStr(std::string_view name)
{
    const auto p = nt::findExecutable(name);
    return p ? p->string() : std::string();
}
inline std::string trimCopy(std::string_view sv)
{
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
    return std::string(sv);
}
inline std::string toLowerAscii(std::string_view sv)
{
    std::string out(sv);
    for (char &c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}
inline std::vector<std::string> splitNonEmptyLines(std::string_view text)
{
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start < text.size()) {
        const auto nl = text.find('\n', start);
        const std::size_t end = (nl == std::string_view::npos) ? text.size() : nl;
        if (end > start) out.emplace_back(text.substr(start, end - start));
        if (nl == std::string_view::npos) break;
        start = nl + 1;
    }
    return out;
}

inline std::size_t countSubstr(std::string_view hay, std::string_view needle)
{
    if (needle.empty()) return 0;
    std::size_t count = 0;
    std::size_t pos = 0;
    while ((pos = hay.find(needle, pos)) != std::string_view::npos) {
        ++count;
        pos += needle.size();
    }
    return count;
}
inline std::string base64Decode(std::string_view input)
{
    static constexpr signed char kDec[256] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    };
    std::string out;
    int val = 0, valb = -8;
    for (unsigned char c : input) {
        if (kDec[c] == -1) {
            if (c == '=') break;
            continue;
        }
        val = (val << 6) + kDec[c];
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<char>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return out;
}
template <typename K, typename V>
inline V jVal(const std::unordered_map<K, V> &m, const K &k)
{
    const auto it = m.find(k);
    return it != m.end() ? it->second : V{};
}
template <typename K, typename V, typename K2>
inline V mapVal(const std::unordered_map<K, V> &m, const K2 &k)
{
    const auto it = m.find(static_cast<K>(k));
    return it != m.end() ? it->second : V{};
}
inline std::string leftJustified(std::string s, std::size_t width, char fill = ' ')
{
    if (s.size() < width) s.append(width - s.size(), fill);
    return s;
}
inline void replaceAllToken(std::string &s, std::string_view tok, std::string_view val)
{
    std::size_t pos = 0;
    while ((pos = s.find(tok, pos)) != std::string::npos) {
        s.replace(pos, tok.size(), val);
        pos += val.size();
    }
}
inline std::string fmtArg1(std::string s, std::string_view a1)
{
    replaceAllToken(s, "%1", a1);
    return s;
}
inline std::string fmtArg2(std::string s, std::string_view a1, std::string_view a2)
{
    replaceAllToken(s, "%1", a1);
    replaceAllToken(s, "%2", a2);
    return s;
}
inline std::string fmtArg3(std::string s, std::string_view a1, std::string_view a2, std::string_view a3)
{
    replaceAllToken(s, "%1", a1);
    replaceAllToken(s, "%2", a2);
    replaceAllToken(s, "%3", a3);
    return s;
}
inline std::string fmtArg4(std::string s, std::string_view a1, std::string_view a2, std::string_view a3, std::string_view a4)
{
    replaceAllToken(s, "%1", a1);
    replaceAllToken(s, "%2", a2);
    replaceAllToken(s, "%3", a3);
    replaceAllToken(s, "%4", a4);
    return s;
}
inline std::string joinVec(const std::vector<std::string> &v, std::string_view sep)
{
    std::string out;
    for (std::size_t i = 0; i < v.size(); ++i) {
        if (i > 0) out.append(sep);
        out.append(v[i]);
    }
    return out;
}
inline std::string jsonStringInner(const std::string &s)
{
    const std::string d = jDump(Json::array({s}));
    return d.size() >= 2 ? d.substr(1, d.size() - 2) : std::string();
}
inline std::vector<std::string> splitChar(std::string_view text, char sep)
{
    std::vector<std::string> out;
    std::size_t start = 0;
    while (true) {
        const auto p = text.find(sep, start);
        if (p == std::string_view::npos) {
            out.emplace_back(text.substr(start));
            break;
        }
        out.emplace_back(text.substr(start, p - start));
        start = p + 1;
    }
    return out;
}

inline std::int64_t nowEpochMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}
inline std::string padZero2(int n)
{
    std::ostringstream oss;
    oss << std::setw(2) << std::setfill('0') << n;
    return oss.str();
}
inline std::string hexPad12(int n)
{
    std::ostringstream oss;
    oss << std::hex << std::setw(12) << std::setfill('0') << n;
    return oss.str();
}
inline std::string repeatStr(std::string_view unit, std::size_t count)
{
    std::string out;
    out.reserve(unit.size() * count);
    for (std::size_t i = 0; i < count; ++i) out.append(unit);
    return out;
}

struct ElapsedTimer {
    std::chrono::steady_clock::time_point t0{};
    void start() { t0 = std::chrono::steady_clock::now(); }
    std::int64_t restart()
    {
        const auto now = std::chrono::steady_clock::now();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - t0).count();
        t0 = now;
        return ms;
    }
    std::int64_t elapsed() const
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
    }
};

class OwnedTcpServer final {
public:
    bool listen(std::uint16_t port = 0) { return m_server.listen(port); }
    std::uint16_t serverPort() const { return m_server.serverPort(); }
    bool hasPendingConnections() const { return m_server.hasPendingConnections(); }
    void onNewConnection(std::function<void()> cb) { m_server.onNewConnection(std::move(cb)); }
    nt::TestSocket *nextPendingConnection()
    {
        auto sock = m_server.nextPendingConnection();
        if (!sock) return nullptr;
        auto *raw = sock.get();
        m_sockets.push_back(std::move(sock));
        return raw;
    }
    muzaiten::native::AliveToken aliveToken() const { return m_alive.token(); }

private:
    muzaiten::native::AliveGuard m_alive;
    nt::TestTcpServer m_server;
    std::vector<std::unique_ptr<nt::TestSocket>> m_sockets;
};

inline void appendLe16(std::string &buf, std::uint16_t v)
{
    buf.push_back(static_cast<char>(v & 0xFFu));
    buf.push_back(static_cast<char>((v >> 8) & 0xFFu));
}
inline void appendLe32(std::string &buf, std::uint32_t v)
{
    buf.push_back(static_cast<char>(v & 0xFFu));
    buf.push_back(static_cast<char>((v >> 8) & 0xFFu));
    buf.push_back(static_cast<char>((v >> 16) & 0xFFu));
    buf.push_back(static_cast<char>((v >> 24) & 0xFFu));
}

inline bool writeSilentWav(const std::string &path, int durationMs = 2000)
{
    constexpr std::uint32_t sampleRate = 8000;
    constexpr std::uint16_t channels = 1;
    constexpr std::uint16_t bitsPerSample = 16;
    const std::uint32_t sampleCount = sampleRate * static_cast<std::uint32_t>(durationMs) / 1000;
    const std::uint32_t dataBytes = sampleCount * channels * (bitsPerSample / 8);

    std::string buf;
    buf.reserve(44 + dataBytes);
    buf.append("RIFF", 4);
    appendLe32(buf, 36 + dataBytes);
    buf.append("WAVEfmt ", 8);
    appendLe32(buf, 16);
    appendLe16(buf, 1);
    appendLe16(buf, channels);
    appendLe32(buf, sampleRate);
    appendLe32(buf, sampleRate * channels * (bitsPerSample / 8));
    appendLe16(buf, static_cast<std::uint16_t>(channels * (bitsPerSample / 8)));
    appendLe16(buf, bitsPerSample);
    buf.append("data", 4);
    appendLe32(buf, dataBytes);
    buf.append(dataBytes, '\0');
    return nt::writeFile(path, buf);
}

inline bool writeTaggedWav(const std::string &path, const char *title, const char *artist, const char *albumArtist,
                    const char *album, const char *date, const char *trackNumber, int durationMs = 1500,
                    std::uint8_t fillByte = 0x11, const char *genre = nullptr, const char *composer = nullptr,
                    int evidenceSeed = -1)
{
    if (!mkpath(std::filesystem::path(path).parent_path().string())) return false;
    constexpr std::uint32_t sampleRate = 8000;
    constexpr std::uint16_t channels = 1;
    constexpr std::uint16_t bitsPerSample = 16;
    const std::uint32_t sampleCount = sampleRate * static_cast<std::uint32_t>(durationMs) / 1000;
    const std::uint32_t dataBytes = sampleCount * channels * (bitsPerSample / 8);
    {
        std::string buf;
        buf.reserve(44 + dataBytes);
        buf.append("RIFF", 4);
        appendLe32(buf, 36 + dataBytes);
        buf.append("WAVEfmt ", 8);
        appendLe32(buf, 16);
        appendLe16(buf, 1);
        appendLe16(buf, channels);
        appendLe32(buf, sampleRate);
        appendLe32(buf, sampleRate * channels * (bitsPerSample / 8));
        appendLe16(buf, static_cast<std::uint16_t>(channels * (bitsPerSample / 8)));
        appendLe16(buf, bitsPerSample);
        buf.append("data", 4);
        appendLe32(buf, dataBytes);
        buf.append(dataBytes, static_cast<char>(fillByte));
        if (!nt::writeFile(path, buf)) return false;
    }
    TagLib::FileRef ref(path.c_str(), false);
    if (ref.isNull() || ref.file() == nullptr) return false;
    TagLib::PropertyMap tags;
    tags.insert("TITLE", TagLib::String(title, TagLib::String::UTF8));
    tags.insert("ARTIST", TagLib::String(artist, TagLib::String::UTF8));
    tags.insert("ALBUMARTIST", TagLib::String(albumArtist, TagLib::String::UTF8));
    tags.insert("ALBUM", TagLib::String(album, TagLib::String::UTF8));
    tags.insert("DATE", TagLib::String(date, TagLib::String::UTF8));
    tags.insert("TRACKNUMBER", TagLib::String(trackNumber, TagLib::String::UTF8));
    tags.insert("DISCNUMBER", TagLib::String("1", TagLib::String::UTF8));
    if (genre != nullptr && genre[0] != '\0') {
        tags.insert("GENRE", TagLib::String(genre, TagLib::String::UTF8));
    }
    if (composer != nullptr && composer[0] != '\0') {
        tags.insert("COMPOSER", TagLib::String(composer, TagLib::String::UTF8));
    }
    if (evidenceSeed >= 0) {
        std::string notes;
        for (int part = 0; part < 24 + evidenceSeed % 17; ++part) {
            const std::string key = std::to_string(evidenceSeed) + '/' + std::to_string(part);
            notes += nt::sha256Hex(key);
        }
        notes += repeatStr(" studio take", 52);
        tags.insert("COMMENT", TagLib::String(notes.c_str(), TagLib::String::UTF8));
        if ((evidenceSeed / 14) % 3 == 0) {
            const auto identifier = [](int id) {
                const std::string value = "00000000-0000-4000-8000-" + hexPad12(id);
                return TagLib::String(value.c_str(), TagLib::String::UTF8);
            };
            tags.insert("MUSICBRAINZ_TRACKID", identifier(evidenceSeed + 1));
            tags.insert("MUSICBRAINZ_RELEASEGROUPID", identifier(100001 + evidenceSeed / 14));
        }
    }
    return ref.file()->setProperties(tags).isEmpty() && ref.file()->save();
}

inline bool writeSolidPng(const std::string &path, int width, int height, std::uint8_t r, std::uint8_t g, std::uint8_t b)
{
    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4, 0);
    for (int i = 0; i < width * height; ++i) {
        rgba[static_cast<std::size_t>(i) * 4 + 0] = r;
        rgba[static_cast<std::size_t>(i) * 4 + 1] = g;
        rgba[static_cast<std::size_t>(i) * 4 + 2] = b;
        rgba[static_cast<std::size_t>(i) * 4 + 3] = 255;
    }
    const auto png = ArtworkCodec::encodePng(
        ArtworkImage{width, height, ArtworkImage::Format::Rgba8888, std::move(rgba)});
    if (png.empty()) return false;
    return nt::writeFile(path, std::span<const std::uint8_t>(png));
}

inline std::string runtimeBinaryPath()
{
    const std::string fromEnv = trimCopy(envStr("MUZAITEN_RUNTIME_BINARY"));
    if (!fromEnv.empty() && nt::fileExists(fromEnv)) return fromEnv;
    const auto adjacent = (nt::executableDir() / "../muzaiten-runtime").lexically_normal();
    if (nt::fileExists(adjacent)) return adjacent.string();
    return {};
}

inline bool inIsolatedTestSession()
{
    return envStr("HOME") == "/tmp/home"
        && envStr("MUZAITEN_STATE_ROOT") == "/tmp/profile";
}

class JsonIpcClient {
public:
    bool connectTo(const std::string &socketPath, int timeoutMs = 5000)
    {
        m_socket.connectToServer(socketPath);
        return nt::waitFor([this] { return m_socket.isConnected(); }, timeoutMs);
    }

    void sendAsync(const std::string &command, const Json &args = Json::object())
    {
        Json req = Json::object({{"command", command}});
        if (!args.empty()) req["args"] = args;
        m_pendingWrite += jDump(req);
        m_pendingWrite.push_back('\n');
    }

    void sendAsyncWithId(const std::string &command, const Json &requestId, const Json &args = Json::object())
    {
        Json req = Json::object({
            {"command", command},
            {"request_id", requestId},
        });
        if (!args.empty()) req["args"] = args;
        m_pendingWrite += jDump(req);
        m_pendingWrite.push_back('\n');
    }

    Json requestWithId(const std::string &command, const Json &requestId,
                       const Json &args = Json::object(), int timeoutMs = 8000)
    {
        sendAsyncWithId(command, requestId, args);
        flush();
        const auto replies = readReplies(1, timeoutMs);
        return replies.empty() ? Json::object() : replies.front();
    }

    void clearEvents() { m_events.clear(); }
    const std::vector<Json> &events() const { return m_events; }
    std::size_t lastReplyBytes() const { return m_lastReplyBytes; }

    void flush()
    {
        if (!m_pendingWrite.empty()) {
            const std::string payload = std::exchange(m_pendingWrite, {});
            m_socket.write(payload);
        }
        m_socket.flush();
    }

    std::vector<Json> readReplies(int expectedCount, int timeoutMs = 10000)
    {
        std::vector<Json> replies;
        replies.reserve(static_cast<std::size_t>(std::max(0, expectedCount)));
        const bool got = nt::waitFor([this, &replies, expectedCount] {
            m_buf += m_socket.readAll();
            std::size_t nl = std::string::npos;
            while (static_cast<int>(replies.size()) < expectedCount && (nl = m_buf.find('\n')) != std::string::npos) {
                const std::size_t frameBytes = nl + 1;
                const std::string line = trimCopy(std::string_view(m_buf.data(), nl));
                m_buf.erase(0, frameBytes);
                if (line.empty()) continue;
                const Json obj = jParseObj(line);
                if (obj.contains("ok")) {
                    m_lastReplyBytes = frameBytes;
                    replies.push_back(obj);
                } else {
                    m_events.push_back(obj);
                }
            }
            return static_cast<int>(replies.size()) >= expectedCount;
        }, timeoutMs);
        return got ? replies : std::vector<Json>{};
    }

    Json request(const std::string &command, const Json &args = Json::object(), int timeoutMs = 8000)
    {
        sendAsync(command, args);
        flush();
        const auto replies = readReplies(1, timeoutMs);
        return replies.empty() ? Json::object() : replies.front();
    }

    bool waitForEvent(const std::function<bool(const Json &)> &pred, int timeoutMs = 5000)
    {
        for (const Json &ev : m_events) {
            if (pred(ev)) return true;
        }
        return nt::waitFor([this, &pred] {
            m_buf += m_socket.readAll();
            std::size_t nl = std::string::npos;
            while ((nl = m_buf.find('\n')) != std::string::npos) {
                const std::string line = trimCopy(std::string_view(m_buf.data(), nl));
                m_buf.erase(0, nl + 1);
                if (line.empty()) continue;
                const Json obj = jParseObj(line);
                m_events.push_back(obj);
                if (pred(obj)) return true;
            }
            return false;
        }, timeoutMs);
    }

    void close()
    {
        m_socket.disconnectFromServer();
        m_socket.close();
    }

private:
    nt::TestSocket m_socket;
    std::string m_pendingWrite;
    std::string m_buf;
    std::vector<Json> m_events;
    std::size_t m_lastReplyBytes = 0;
};

inline bool writeSelectedCoreFixture(const AppPaths::Profile &profile,
                              const muzaiten::domain::DomainIdentity &identity)
{
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;
    const auto writePrivate = [](const std::string &path, const Value &record) {
        const auto bytes = encodeRecord(record);
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) return false;
        std::size_t off = 0;
        while (off < bytes.size()) {
            const ssize_t n = ::write(fd, bytes.data() + off, bytes.size() - off);
            if (n <= 0) {
                ::close(fd);
                return false;
            }
            off += static_cast<std::size_t>(n);
        }
        return ::close(fd) == 0;
    };

    const std::string operation = "ipc-v2-fixture";
    Value::Array source;
    source.push_back(Value{GenerationId::mint().text()});
    source.push_back(Value{TypeId::mint("origin").format()});
    source.push_back(Value{TypeId::mint("origin").format()});
    Value::Array installed;
    installed.push_back(Value{identity.installation});
    installed.push_back(Value{identity.coreOrigin});
    installed.push_back(Value{identity.historyOrigin});

    Value::Map receipt;
    receipt.emplace_back(Value{std::string("version")}, Value{std::uint64_t{1}});
    receipt.emplace_back(Value{std::string("operation")}, Value{operation});
    receipt.emplace_back(Value{std::string("listener")}, Value{identity.localListener});
    receipt.emplace_back(Value{std::string("source")}, Value{std::move(source)});
    receipt.emplace_back(Value{std::string("installed")}, Value{std::move(installed)});
    receipt.emplace_back(Value{std::string("generation")}, Value{TypeId::mint("generation").format()});
    receipt.emplace_back(Value{std::string("digest")}, Value{Bytes(32, 0)});

    Value::Map selected;
    selected.emplace_back(Value{std::string("version")}, Value{std::uint64_t{1}});
    selected.emplace_back(Value{std::string("operation")}, Value{operation});
    selected.emplace_back(Value{std::string("generation")}, Value{identity.installation});
    return writePrivate(joinPath(profile.root, "checkpoint-restore.cbor"), Value{std::move(receipt)})
        && writePrivate(joinPath(profile.data, "generations/selected.cbor"), Value{std::move(selected)});
}

inline bool waitForExtensionCatalogueReady(JsonIpcClient &client, const std::string &extensionId)
{
    return nt::waitFor([&] {
        const Json status = client.request("extensions-status", Json::object({{"id", extensionId}}));
        const Json extensions = jArr(status, "extensions");
        if (extensions.empty()) return false;
        const Json readiness = jArr(asObj(extensions.front()), "readiness");
        for (const Json &value : readiness) {
            const Json row = asObj(value);
            if (jStr(row, "capability") == "catalogue"
                && jStr(row, "state") == "ready"
                && !jStr(row, "connection").empty()) {
                return true;
            }
        }
        return false;
    }, 10000);
}

struct RuntimeFixture {
    nt::TempDir tempDir;
    nt::TempDir endpointDir{nt::TempDir::createIn(envStr("XDG_RUNTIME_DIR", "/tmp"), "v2")};
    std::string homeDir;
    std::string runDir = endpointDir.pathString();
    std::string stateRoot;
    std::string dataDir;
    std::string stateDir;
    std::string mediaDir;
    std::string album1Dir;
    std::string album2Dir;
    std::string track1Path;
    std::string track2Path;
    std::string track3Path;
    std::string track4Path;
    std::string unsupportedPath;
    std::string coreGeneration;
    std::optional<muzaiten::domain::CorePath> corePath;
    std::string socketPath;
    std::string prevRuntimeDir;
    bool hasPrevRuntimeDir = false;
    nt::AsyncProcess process;

    bool seed(bool sameTitle = false)
    {
        if (!tempDir.isValid()) return false;
        const std::string root = tempDir.pathString();
        homeDir = joinPath(root, "home");
        stateRoot = joinPath(root, "profile");
        dataDir = joinPath(stateRoot, "data");
        stateDir = joinPath(stateRoot, "state");
        mediaDir = joinPath(root, "music");
        album1Dir = joinPath(mediaDir, "ArtistAlpha/AlbumOne");
        album2Dir = joinPath(mediaDir, "ArtistBeta/AlbumTwo");

        for (const std::string &d : {homeDir, runDir, stateRoot, dataDir, stateDir,
                                     joinPath(stateRoot, "cache"),
                                     joinPath(stateRoot, "config"),
                                     joinPath(root, "xdg-data"),
                                     joinPath(root, "xdg-state"),
                                     joinPath(root, "xdg-cache"),
                                     joinPath(root, "xdg-config"),
                                     album1Dir, album2Dir}) {
            if (!mkpath(d)) return false;
        }
        ::chmod(runDir.c_str(), 0700);
        ::chmod(joinPath(stateRoot, "cache").c_str(), 0700);

        track1Path = joinPath(album1Dir, "01-cafe-sunrise.wav");
        track2Path = joinPath(album1Dir, "02-midnight-echo.wav");
        track3Path = joinPath(album2Dir, "01-neon-drift.wav");
        unsupportedPath = joinPath(album1Dir, "notes.txt");

        if (!writeSilentWav(track1Path, 2000)) return false;
        if (!writeSilentWav(track2Path, 3000)) return false;
        if (!writeSilentWav(track3Path, 2500)) return false;
        if (!writeSolidPng(joinPath(album1Dir, "cover.png"), 160, 160, 40, 120, 220)) return false;
        if (!nt::writeFile(unsupportedPath, "liner notes\n")) return false;

        const auto makeTrack = [](const std::string &path, const std::string &title, const std::string &artist,
                                  const std::string &albumArtist, const std::string &album, const std::string &date,
                                  int trackNo, std::int64_t durationMs, const std::string &genre) {
            Track t;
            t.path = path;
            t.parentDir = std::filesystem::path(path).parent_path().string();
            t.filename = std::filesystem::path(path).filename().string();
            t.title = title;
            t.artistName = artist;
            t.albumArtistName = albumArtist;
            t.albumTitle = album;
            t.date = date;
            t.originalDate = date;
            t.trackNumber = trackNo;
            t.discNumber = 1;
            t.durationMs = durationMs;
            t.codec = "wav";
            t.sampleRateHz = 44100;
            t.bitrateKbps = 1411;
            t.bitDepth = 16;
            t.channels = 2;
            t.fileSize = fileSize64(path);
            t.fileMtime = fileMtimeSecs(path);
            MetadataBlob::FullMetadata meta;
            meta.codec = t.codec;
            meta.sampleRateHz = t.sampleRateHz;
            meta.bitrateKbps = t.bitrateKbps;
            meta.bitDepth = t.bitDepth;
            meta.channels = t.channels;
            meta.tags.emplace("GENRE", std::vector<std::string>{genre});
            meta.tags.emplace("TITLE", std::vector<std::string>{title});
            const auto encoded = MetadataBlob::encode(meta);
            t.fullMetadataBlob = encoded.data;
            t.fullMetadataRawSize = encoded.rawSize;
            return t;
        };

        const Track t1 = makeTrack(track1Path, "Café Sunrise", "Artist Alpha",
                                   "Artist Alpha", "Album One", "2021",
                                   1, 2000, "Ambient");
        const Track t2 = makeTrack(track2Path, "Midnight Echo", "Artist Alpha",
                                   "Artist Alpha", "Album One", "2021",
                                   2, 3000, "Ambient");
        const Track t3 = makeTrack(track3Path, "Neon Drift", "Artist Beta",
                                   "Artist Beta", sameTitle ? "Album One" : "Album Two", "2023",
                                   1, 2500, "Electronic");

        {
            Database db("seed-ipc-v2");
            if (!db.open(joinPath(dataDir, "library.sqlite"))) return false;
            ScanRoot sr;
            sr.name = "Synthetic";
            sr.path = mediaDir;
            sr.scanEnabled = true;
            sr.libraryEnabled = true;
            if (!db.saveScanRoot(sr)) return false;
            if (!db.upsertTrack(t1) || !db.upsertTrack(t2) || !db.upsertTrack(t3)) return false;
        }
        {
            ListenHistoryStore history(joinPath(dataDir, "history.sqlite"));
            if (!history.isOpen()) return false;
            history.recordListen(t1, 1700000100, {ListenHistoryStore::LastFm});
            history.recordListen(t3, 1700000200, {ListenHistoryStore::ListenBrainz});
        }
        return true;
    }

    bool seedCore(bool publishSelection = false)
    {
        using namespace muzaiten::domain;
        if (!tempDir.isValid()) return false;
        const std::string root = tempDir.pathString();
        homeDir = joinPath(root, "home");
        stateRoot = joinPath(root, "profile");
        dataDir = joinPath(stateRoot, "data");
        stateDir = joinPath(stateRoot, "state");
        mediaDir = joinPath(root, "music");
        album1Dir = joinPath(mediaDir, "ArtistAlpha/AlbumOne");
        album2Dir = joinPath(mediaDir, "ArtistBeta/AlbumTwo");

        for (const std::string &d : {homeDir, runDir, stateRoot, dataDir, stateDir,
                                     joinPath(stateRoot, "cache"),
                                     joinPath(stateRoot, "config"),
                                     joinPath(root, "xdg-data"),
                                     joinPath(root, "xdg-state"),
                                     joinPath(root, "xdg-cache"),
                                     joinPath(root, "xdg-config"),
                                     album1Dir, album2Dir}) {
            if (!mkpath(d)) return false;
        }
        ::chmod(runDir.c_str(), 0700);
        ::chmod(stateRoot.c_str(), 0700);
        ::chmod(dataDir.c_str(), 0700);
        ::chmod(stateDir.c_str(), 0700);
        ::chmod(joinPath(stateRoot, "cache").c_str(), 0700);

        track1Path = joinPath(album1Dir, "01-aurora.wav");
        track2Path = joinPath(album1Dir, "02-borealis.wav");
        track3Path = joinPath(album2Dir, "01-cobalt.wav");
        track4Path = joinPath(album2Dir, "02-dusk.wav");

        if (!writeTaggedWav(track1Path, "Aurora", "Artist Alpha", "Artist Alpha", "Album One", "2020", "1/2", 1500, 0x11))
            return false;
        if (!writeTaggedWav(track2Path, "Borealis", "Artist Alpha", "Artist Alpha", "Album One", "2020", "2/2", 1800, 0x22))
            return false;
        if (!writeTaggedWav(track3Path, "Cobalt", "Artist Beta", "Artist Beta", "Album Two", "2022", "1/2", 2000, 0x33))
            return false;
        if (!writeTaggedWav(track4Path, "Dusk", "Artist Beta", "Artist Beta", "Album Two", "2022", "2/2", 2200, 0x44))
            return false;

        {
            Database db("seed-ipc-v2-core");
            if (!db.open(joinPath(dataDir, "library.sqlite"))) return false;
            ScanRoot sr;
            sr.name = "CoreSynthetic";
            sr.path = mediaDir;
            sr.scanEnabled = true;
            sr.libraryEnabled = true;
            if (!db.saveScanRoot(sr)) return false;
        }

        const nt::ScopedEnv envStateRoot("MUZAITEN_STATE_ROOT", stateRoot);

        const auto profile = AppPaths::resolveProfile();
        const auto gen = GenerationId::mint();
        const auto pair = HistoryPath::checked(profile, gen);
        if (!pair) return false;
        coreGeneration = gen.text();
        corePath = pair->corePath();

        std::optional<CoreResult<void>> opened;
        DomainCoordinator coord(*pair, DomainOpen::InitializePair, [&](CoreResult<void> res) {
            opened = std::move(res);
        });
        if (!nt::waitFor([&] { return opened.has_value(); }, 10000)) return false;
        if (!opened.has_value() || !opened->has_value()) return false;

        const auto identity = coord.identity();
        bool closed = false;
        coord.close([&] { closed = true; });
        if (!nt::waitFor([&] { return closed; }, 5000)) return false;
        return closed && (!publishSelection || (identity && writeSelectedCoreFixture(profile, *identity)));
    }

    bool seedSlice2Legacy()
    {
        if (!tempDir.isValid()) return false;
        const std::string root = tempDir.pathString();
        homeDir = joinPath(root, "home");
        stateRoot = joinPath(root, "profile");
        dataDir = joinPath(stateRoot, "data");
        stateDir = joinPath(stateRoot, "state");
        mediaDir = joinPath(root, "music");
        album1Dir = joinPath(mediaDir, "ArtistAlpha/ZetaDawn");
        album2Dir = joinPath(mediaDir, "ArtistBeta/AlphaNight");

        for (const std::string &d : {homeDir, runDir, stateRoot, dataDir, stateDir,
                                     joinPath(stateRoot, "cache"),
                                     joinPath(stateRoot, "config"),
                                     joinPath(root, "xdg-data"),
                                     joinPath(root, "xdg-state"),
                                     joinPath(root, "xdg-cache"),
                                     joinPath(root, "xdg-config"),
                                     album1Dir, album2Dir}) {
            if (!mkpath(d)) return false;
        }
        ::chmod(runDir.c_str(), 0700);
        ::chmod(joinPath(stateRoot, "cache").c_str(), 0700);

        track1Path = joinPath(album1Dir, "01-prelude.wav");
        track2Path = joinPath(album1Dir, "02-nocturne.wav");
        track3Path = joinPath(album1Dir, "03-finale.wav");
        track4Path = joinPath(album2Dir, "01-solstice.wav");

        if (!writeSilentWav(track1Path, 1500)) return false;
        if (!writeSilentWav(track2Path, 1600)) return false;
        if (!writeSilentWav(track3Path, 1700)) return false;
        if (!writeSilentWav(track4Path, 1800)) return false;

        const auto makeTrack = [](const std::string &path, const std::string &title, const std::string &artist,
                                  const std::string &albumArtist, const std::string &album, const std::string &date,
                                  int trackNo, std::int64_t durationMs, const std::string &genre,
                                  const std::string &composer, std::int64_t mtime) {
            Track t;
            t.path = path;
            t.parentDir = std::filesystem::path(path).parent_path().string();
            t.filename = std::filesystem::path(path).filename().string();
            t.title = title;
            t.artistName = artist;
            t.albumArtistName = albumArtist;
            t.albumTitle = album;
            t.date = date;
            t.originalDate = date;
            t.trackNumber = trackNo;
            t.discNumber = 1;
            t.durationMs = durationMs;
            t.codec = "wav";
            t.sampleRateHz = 44100;
            t.bitrateKbps = 1411;
            t.bitDepth = 16;
            t.channels = 2;
            t.fileSize = fileSize64(path);
            t.fileMtime = mtime;
            MetadataBlob::FullMetadata meta;
            meta.codec = t.codec;
            meta.sampleRateHz = t.sampleRateHz;
            meta.bitrateKbps = t.bitrateKbps;
            meta.bitDepth = t.bitDepth;
            meta.channels = t.channels;
            meta.tags.emplace("GENRE", std::vector<std::string>{genre});
            meta.tags.emplace("COMPOSER", std::vector<std::string>{composer});
            meta.tags.emplace("TITLE", std::vector<std::string>{title});
            const auto encoded = MetadataBlob::encode(meta);
            t.fullMetadataBlob = encoded.data;
            t.fullMetadataRawSize = encoded.rawSize;
            return t;
        };

        const Track t1 = makeTrack(track1Path, "Prelude", "Soloist One",
                                   "Artist Alpha", "Zeta Dawn", "2024",
                                   1, 1500, "Ambient", "Clara Schumann", 1700001000);
        const Track t2 = makeTrack(track2Path, "Nocturne", "Soloist Two",
                                   "Artist Alpha", "Zeta Dawn", "2024",
                                   2, 1600, "Ambient", "Clara Schumann", 1700001001);
        const Track t3 = makeTrack(track3Path, "Finale", "Soloist One",
                                   "Artist Alpha", "Zeta Dawn", "2024",
                                   3, 1700, "Classical", "Maurice Ravel", 1700001002);
        const Track t4 = makeTrack(track4Path, "Solstice", "Soloist Three",
                                   "Artist Beta", "Alpha Night", "2019",
                                   1, 1800, "Jazz", "Erik Satie", 1700009000);

        {
            Database db("seed-slice2-legacy");
            if (!db.open(joinPath(dataDir, "library.sqlite"))) return false;
            ScanRoot sr;
            sr.name = "Slice2Legacy";
            sr.path = mediaDir;
            sr.scanEnabled = true;
            sr.libraryEnabled = true;
            if (!db.saveScanRoot(sr)) return false;
            if (!db.upsertTrack(t1) || !db.upsertTrack(t2) || !db.upsertTrack(t3) || !db.upsertTrack(t4)) return false;
            if (!db.setUserAlbumRating("Artist Alpha", "Zeta Dawn", 60)) return false;
            if (!db.setUserAlbumRating("Artist Beta", "Alpha Night", 95)) return false;
        }
        {
            ListenHistoryStore history(joinPath(dataDir, "history.sqlite"));
            if (!history.isOpen()) return false;
            history.recordListen(t1, 1700000100, {ListenHistoryStore::LastFm});
            history.recordListen(t2, 1700000200, {ListenHistoryStore::LastFm});
            history.recordListen(t4, 1700000300, {ListenHistoryStore::ListenBrainz});
        }
        return true;
    }

    bool seedSlice2Core()
    {
        using namespace muzaiten::domain;
        if (!tempDir.isValid()) return false;
        const std::string root = tempDir.pathString();
        homeDir = joinPath(root, "home");
        stateRoot = joinPath(root, "profile");
        dataDir = joinPath(stateRoot, "data");
        stateDir = joinPath(stateRoot, "state");
        mediaDir = joinPath(root, "music");
        album1Dir = joinPath(mediaDir, "ArtistAlpha/ZetaDawn");
        album2Dir = joinPath(mediaDir, "ArtistBeta/AlphaNight");

        for (const std::string &d : {homeDir, runDir, stateRoot, dataDir, stateDir,
                                     joinPath(stateRoot, "cache"),
                                     joinPath(stateRoot, "config"),
                                     joinPath(root, "xdg-data"),
                                     joinPath(root, "xdg-state"),
                                     joinPath(root, "xdg-cache"),
                                     joinPath(root, "xdg-config"),
                                     album1Dir, album2Dir}) {
            if (!mkpath(d)) return false;
        }
        ::chmod(runDir.c_str(), 0700);
        ::chmod(stateRoot.c_str(), 0700);
        ::chmod(dataDir.c_str(), 0700);
        ::chmod(stateDir.c_str(), 0700);
        ::chmod(joinPath(stateRoot, "cache").c_str(), 0700);

        track1Path = joinPath(album1Dir, "01-prelude.wav");
        track2Path = joinPath(album1Dir, "02-nocturne.wav");
        track3Path = joinPath(album1Dir, "03-finale.wav");
        track4Path = joinPath(album2Dir, "01-solstice.wav");

        if (!writeTaggedWav(track1Path, "Prelude", "Soloist One", "Artist Alpha", "Zeta Dawn", "2024", "1/3",
                            1500, 0x11, "Ambient", "Clara Schumann"))
            return false;
        if (!writeTaggedWav(track2Path, "Nocturne", "Soloist Two", "Artist Alpha", "Zeta Dawn", "2024", "2/3",
                            1600, 0x22, "Ambient", "Clara Schumann"))
            return false;
        if (!writeTaggedWav(track3Path, "Finale", "Soloist One", "Artist Alpha", "Zeta Dawn", "2024", "3/3",
                            1700, 0x33, "Classical", "Maurice Ravel"))
            return false;
        if (!writeTaggedWav(track4Path, "Solstice", "Soloist Three", "Artist Beta", "Alpha Night", "2019", "1/1",
                            1800, 0x44, "Jazz", "Erik Satie"))
            return false;

        {
            Database db("seed-slice2-core");
            if (!db.open(joinPath(dataDir, "library.sqlite"))) return false;
            ScanRoot sr;
            sr.name = "Slice2Core";
            sr.path = mediaDir;
            sr.scanEnabled = true;
            sr.libraryEnabled = true;
            if (!db.saveScanRoot(sr)) return false;
        }

        const nt::ScopedEnv envStateRoot("MUZAITEN_STATE_ROOT", stateRoot);

        const auto profile = AppPaths::resolveProfile();
        const auto gen = GenerationId::mint();
        const auto pair = HistoryPath::checked(profile, gen);
        if (!pair) return false;
        coreGeneration = gen.text();
        corePath = pair->corePath();

        std::optional<CoreResult<void>> opened;
        DomainCoordinator coord(*pair, DomainOpen::InitializePair, [&](CoreResult<void> res) {
            opened = std::move(res);
        });
        if (!nt::waitFor([&] { return opened.has_value(); }, 10000)) return false;
        if (!opened.has_value() || !opened->has_value()) return false;

        bool closed = false;
        coord.close([&] { closed = true; });
        return nt::waitFor([&] { return closed; }, 5000);
    }

    void selectEndpoint()
    {
        hasPrevRuntimeDir = hasEnv("XDG_RUNTIME_DIR");
        prevRuntimeDir = envStr("XDG_RUNTIME_DIR");
        ::setenv("XDG_RUNTIME_DIR", runDir.c_str(), 1);
        socketPath = IpcSocket::serverPath(stateDir);
    }

    bool start(bool useSelectedGeneration = false)
    {
        const std::string binary = runtimeBinaryPath();
        if (binary.empty()) return false;
        if (socketPath.empty()) selectEndpoint();

        nt::ProcessSpec spec;
        spec.inheritEnvironment = true;
        for (char **env = environ; env && *env; ++env) {
            std::string_view entry(*env);
            const auto eq = entry.find('=');
            if (eq == std::string_view::npos) continue;
            const auto k = entry.substr(0, eq);
            if (k.starts_with("MUZAITEN_") || k.starts_with("XDG_")
                || k.starts_with("LASTFM_") || k == "HOME") {
                spec.unsetEnv.emplace_back(k);
            }
        }
        const std::string root = tempDir.pathString();
        spec.env = {
            {"HOME", homeDir},
            {"XDG_RUNTIME_DIR", runDir},
            {"XDG_DATA_HOME", joinPath(root, "xdg-data")},
            {"XDG_STATE_HOME", joinPath(root, "xdg-state")},
            {"XDG_CACHE_HOME", joinPath(root, "xdg-cache")},
            {"XDG_CONFIG_HOME", joinPath(root, "xdg-config")},
            {"MUZAITEN_STATE_ROOT", stateRoot},
            {"MUZAITEN_DEMO_SILENT_AUDIO", "1"},
            {"MUZAITEN_AUDIO_SINK", "fakesink"},
            {"MUZAITEN_TEST_DISABLE_LASTFM_CREDENTIALS", "1"},
            {"QT_QPA_PLATFORM", "offscreen"},
            {"GIO_USE_VFS", "local"},
        };
        if (!coreGeneration.empty()) {
            spec.env.emplace_back("MUZAITEN_STORE_GENERATION",
                                  useSelectedGeneration ? std::string("selected") : coreGeneration);
        }

        std::string program = binary;
        std::vector<std::string> args{"--state-root", stateRoot};
        const std::string dbusSession = findExecStr("dbus-run-session");
        if (!inIsolatedTestSession() && !dbusSession.empty()) {
            args.insert(args.begin(), binary);
            args.insert(args.begin(), "--");
            program = dbusSession;
        }
        spec.executable = program;
        spec.args = std::move(args);
        if (!process.start(spec)) return false;
        if (!process.waitForStarted(5000)) return false;

        return nt::waitFor([this] {
            if (!process.isRunning() || !nt::fileExists(socketPath)) return false;
            JsonIpcClient probe;
            if (!probe.connectTo(socketPath, 500)) return false;
            const Json rep = probe.request("runtime-info", Json::object(), 1500);
            probe.close();
            return jBool(rep, "ok") && jBool(rep, "startup_complete");
        }, 15000);
    }

    void stop()
    {
        if (process.isRunning()) {
            JsonIpcClient stopper;
            if (stopper.connectTo(socketPath, 1000)) {
                (void)stopper.request("runtime-shutdown", Json::object({{"wait", true}}), 5000);
                stopper.close();
            }
            if (!process.waitForFinished(5000)) {
                process.terminate();
                if (!process.waitForFinished(3000)) {
                    process.kill();
                    (void)process.waitForFinished(2000);
                }
            }
        }
    }

    ~RuntimeFixture()
    {
        stop();
        if (hasPrevRuntimeDir) ::setenv("XDG_RUNTIME_DIR", prevRuntimeDir.c_str(), 1);
        else ::unsetenv("XDG_RUNTIME_DIR");
    }
};



inline bool writeGradientCoverPng(const std::string &path, int w, int h, int seed, std::string *bytesOut = nullptr)
{
    muzaiten::artwork::RawImage img;
    img.width = w;
    img.height = h;
    img.format = muzaiten::artwork::PixelFormat::Rgb888;
    img.pixels.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 3);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * static_cast<std::size_t>(w)
                                   + static_cast<std::size_t>(x)) * 3;
            img.pixels[i] = static_cast<std::uint8_t>(((x * 255) / std::max(1, w - 1) + seed * 31) & 255);
            img.pixels[i + 1] = static_cast<std::uint8_t>(((y * 255) / std::max(1, h - 1) + seed * 53) & 255);
            img.pixels[i + 2] = static_cast<std::uint8_t>((((x ^ y) * 7) + seed * 97) & 255);
        }
    }
    const auto png = muzaiten::artwork::encodePng(img, 3);
    if (png.empty()) return false;
    LocalFile file(path);
    if (!file.open(OpenWriteOnly | OpenTruncate)) return false;
    const std::string raw(reinterpret_cast<const char *>(png.data()), static_cast<std::size_t>(png.size()));
    if (bytesOut != nullptr) *bytesOut = raw;
    return file.write(raw) == raw.size();
}

inline std::vector<std::uint8_t> makeGradientCoverJpegBytes(int w, int h, int seed)
{
    muzaiten::artwork::RawImage img;
    img.width = w;
    img.height = h;
    img.format = muzaiten::artwork::PixelFormat::Rgb888;
    img.pixels.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 3);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * static_cast<std::size_t>(w)
                                   + static_cast<std::size_t>(x)) * 3;
            img.pixels[i] = static_cast<std::uint8_t>(((x * 255) / std::max(1, w - 1) + seed * 31) & 255);
            img.pixels[i + 1] = static_cast<std::uint8_t>(((y * 255) / std::max(1, h - 1) + seed * 53) & 255);
            img.pixels[i + 2] = static_cast<std::uint8_t>((((x ^ y) * 7) + seed * 97) & 255);
        }
    }
    return muzaiten::artwork::encodeJpeg(img, 256, 88);
}

inline Json findSyncResultByKey(const Json &reply, const std::string &key)
{
    for (const Json &v : jArr(reply, std::string("results"))) {
        const Json obj = asObj(v);
        if (jStr(obj, std::string("key")) == key) return obj;
    }
    return {};
}

} // namespace ipc_v2_test

class RuntimeIpcV2Test final {
public:
    NT_SUITE(RuntimeIpcV2Test)
        NT_CASE(secondaryWorkflowsLegacy)
        NT_CASE(secondaryWorkflowsCore)
        NT_CASE(linkedPlaylistDuplicates)
        NT_CASE(fullV2SurfaceEndToEnd)
        NT_CASE(filesListingSnapshots)
        NT_CASE(filesListingFromCoreCatalogue)
        NT_CASE(queueAvailabilityAndPlayNext)
        NT_CASE(playbackSpectrum)
        NT_CASE(occurrenceStallAndSkipNotice)
        NT_CASE(coreGenerationEndToEndAndPipelinedReads)
        NT_CASE(libraryProjectionAcrossRestarts)
        NT_CASE(selectedCoreGenerationLibraryAndPlayback)
        NT_CASE(multiplexedUncappedTrackAdvanceAndArtworkStatus)
        NT_CASE(umberActorsAcrossDedupExpiry)
        NT_DATA_CASE(repeatedCommandsRunOnce)
        NT_DATA_CASE(pausedExtensionQueueRecovery)
        NT_CASE(playlistActivationSkipsUnplayableRows)
        NT_CASE(completeCorePlaylistInputs)
        NT_DATA_CASE(playlistOrderedEdits)
        NT_DATA_CASE(playlistEditions)
        NT_DATA_CASE(importedPlaylistLifecycle)
        NT_CASE(slice2ParityLegacy)
        NT_CASE(slice2ParityCore)
        NT_CASE(extensionStatusJsonSerializesDestinations)
        NT_CASE(extensionVaultPolicyAndSignIn)
        NT_CASE(uncachedExtensionArtworkResolve)
        NT_CASE(slice5DialogsAndScrobblers)
        NT_CASE(uiLegacySettingsExportReadOnly)
        NT_CASE(multiPageExtensionDetailDirectActions)
        NT_CASE(catalogueContinuationAcrossSurfaces)
        NT_DATA_CASE(trackEntityLinks)
        NT_CASE(typedTrackDetailsAndErrors)
        NT_CASE(coreExtensionAndTrackSwitchRatings)
        NT_CASE(scanCancelPersistsPauseResumeDiscardAndCorePendingCount)
        NT_CASE(libraryReadSupersessionArtworkReservationAndMpdCancel)
        NT_CASE(draft5EntryProvenanceMarksAnd64KiBComment)
        NT_CASE(queueGeneratedProvenanceSurvivesRestartAndEmitsDraft6EntryEvidence)
        NT_CASE(catalogueSilentEvictionEmitsEventAndRetainsTombstone)
        NT_CASE(artworkSyncDwellAdmissionAndCoalescedReadyPush)
        NT_CASE(localArtworkChangesWakeVisibleConsumers)
        NT_CASE(artworkCoreCrossServiceResolutionPrecedence)
        NT_CASE(artworkPostDeliverySigningAndScanHoldback)
        NT_CASE(artworkColdLocalBeatsWarmCoreAndBatchHardening)
        NT_CASE(extensionArtworkDownsizedTargetSideAndDigestIntegrity)
        NT_CASE(scanConfigExcludedDirectoriesPersistenceAndReset)
        NT_CASE(queuePlayConfigAndExtensionQueueSemantics)
        NT_CASE(artworkCoreLowerTierFallbackAndTransientExtensionMiss)
        NT_CASE(recommendedTracksSurvivesTailMoveAfterExhaustion)
        NT_CASE(artworkForceCheckStillUsesCoreFallback)
        NT_CASE(artworkMetaCacheProjectionAndPinIsolation)
        NT_CASE(batchedDetailHydrationPatchesLiveQueueAndEmitsListingId)
        NT_CASE(debugTelemetryExplainAndJsonlPrivacy)
        NT_CASE(artworkAvgRgbOmitWhenUnknownAndTelemetryExplainDefaults)
        NT_DATA_CASE(extensionArtworkItemFetchSelfHealCatalogueSubjectAndCacheClear)
        NT_CASE(artworkCacheClearToleratesUnknownMethod)
        NT_CASE(extensionSettingsIpcContract)
        NT_CASE(scrobbleThresholdIpcAndPersistence)
        NT_CASE(largeCommentPlaylistPagingAndRestartPreservation)
        NT_CASE(idleMemoryTrimDisarmsWhenIdleAndPreservesBrowseAndSearch)
        NT_CASE(observedPlaylistsReadEnrichesArtworkWithAccountIsolation)
        NT_CASE(playlistTracksHydratesAndUnpinnedMetaCacheAllowsPublicFetch)
        NT_CASE(playlistExtensionTracksCoreAndLegacy)
        NT_CASE(transientCommunityPlaylistsStayTransientAndSaveCopy)
        NT_CASE(remotePlaylistCreateSyncCoreIndependentAndQueueDecoupling)
        NT_CASE(accountAvatarProtocolCachingAndRetirement)
        NT_CASE(adminReadOnlyCommandsEmitNoDeltaOrWatermark)
        NT_CASE(auditHardeningPolicyTierRoutesArtworkBackpressureAndDeferredRadio)
        NT_CASE(playbackPriorityPausesBackgroundArtworkAndBackfillAndReservesCriticalArtSlots)
    NT_END_SUITE()

    void exerciseCataloguePages(bool longPages);

    void secondaryWorkflowsLegacy();
    void secondaryWorkflowsCore();
    void linkedPlaylistDuplicates();
    void fullV2SurfaceEndToEnd();
    void filesListingSnapshots();
    void filesListingFromCoreCatalogue();
    void queueAvailabilityAndPlayNext();
    void playbackSpectrum();
    void occurrenceStallAndSkipNotice();
    void coreGenerationEndToEndAndPipelinedReads();
    void libraryProjectionAcrossRestarts();
    void selectedCoreGenerationLibraryAndPlayback();
    void multiplexedUncappedTrackAdvanceAndArtworkStatus();
    void umberActorsAcrossDedupExpiry();
    void repeatedCommandsRunOnce_data();
    void repeatedCommandsRunOnce();
    void pausedExtensionQueueRecovery_data();
    void pausedExtensionQueueRecovery();
    void playlistActivationSkipsUnplayableRows();
    void completeCorePlaylistInputs();
    void playlistOrderedEdits_data();
    void playlistOrderedEdits();
    void playlistEditions_data();
    void playlistEditions();
    void importedPlaylistLifecycle_data();
    void importedPlaylistLifecycle();
    void slice2ParityLegacy();
    void slice2ParityCore();
    void extensionStatusJsonSerializesDestinations();
    void extensionVaultPolicyAndSignIn();
    void uncachedExtensionArtworkResolve();
    void slice5DialogsAndScrobblers();
    void uiLegacySettingsExportReadOnly();
    void multiPageExtensionDetailDirectActions();
    void catalogueContinuationAcrossSurfaces();
    void trackEntityLinks_data();
    void trackEntityLinks();
    void typedTrackDetailsAndErrors();
    void coreExtensionAndTrackSwitchRatings();
    void scanCancelPersistsPauseResumeDiscardAndCorePendingCount();
    void libraryReadSupersessionArtworkReservationAndMpdCancel();
    void draft5EntryProvenanceMarksAnd64KiBComment();
    void queueGeneratedProvenanceSurvivesRestartAndEmitsDraft6EntryEvidence();
    void catalogueSilentEvictionEmitsEventAndRetainsTombstone();
    void artworkSyncDwellAdmissionAndCoalescedReadyPush();
    void localArtworkChangesWakeVisibleConsumers();
    void artworkCoreCrossServiceResolutionPrecedence();
    void artworkPostDeliverySigningAndScanHoldback();
    void artworkColdLocalBeatsWarmCoreAndBatchHardening();
    void extensionArtworkDownsizedTargetSideAndDigestIntegrity();
    void scanConfigExcludedDirectoriesPersistenceAndReset();
    void queuePlayConfigAndExtensionQueueSemantics();
    void artworkCoreLowerTierFallbackAndTransientExtensionMiss();
    void recommendedTracksSurvivesTailMoveAfterExhaustion();
    void artworkForceCheckStillUsesCoreFallback();
    void artworkMetaCacheProjectionAndPinIsolation();
    void batchedDetailHydrationPatchesLiveQueueAndEmitsListingId();
    void debugTelemetryExplainAndJsonlPrivacy();
    void artworkAvgRgbOmitWhenUnknownAndTelemetryExplainDefaults();
    void extensionArtworkItemFetchSelfHealCatalogueSubjectAndCacheClear_data();
    void extensionArtworkItemFetchSelfHealCatalogueSubjectAndCacheClear();
    void artworkCacheClearToleratesUnknownMethod();
    void extensionSettingsIpcContract();
    void scrobbleThresholdIpcAndPersistence();
    void largeCommentPlaylistPagingAndRestartPreservation();
    void idleMemoryTrimDisarmsWhenIdleAndPreservesBrowseAndSearch();
    void observedPlaylistsReadEnrichesArtworkWithAccountIsolation();
    void playlistTracksHydratesAndUnpinnedMetaCacheAllowsPublicFetch();
    void playlistExtensionTracksCoreAndLegacy();
    void transientCommunityPlaylistsStayTransientAndSaveCopy();
    void remotePlaylistCreateSyncCoreIndependentAndQueueDecoupling();
    void accountAvatarProtocolCachingAndRetirement();
    void adminReadOnlyCommandsEmitNoDeltaOrWatermark();
    void auditHardeningPolicyTierRoutesArtworkBackpressureAndDeferredRadio();
    void playbackPriorityPausesBackgroundArtworkAndBackfillAndReservesCriticalArtSlots();
};
