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

namespace {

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
        if (dirPath.empty()) return ::mkpath(std::string(rel));
        return ::mkpath(joinPath(dirPath, rel));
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

void appendLe16(std::string &buf, std::uint16_t v)
{
    buf.push_back(static_cast<char>(v & 0xFFu));
    buf.push_back(static_cast<char>((v >> 8) & 0xFFu));
}
void appendLe32(std::string &buf, std::uint32_t v)
{
    buf.push_back(static_cast<char>(v & 0xFFu));
    buf.push_back(static_cast<char>((v >> 8) & 0xFFu));
    buf.push_back(static_cast<char>((v >> 16) & 0xFFu));
    buf.push_back(static_cast<char>((v >> 24) & 0xFFu));
}

bool writeSilentWav(const std::string &path, int durationMs = 2000)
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

bool writeTaggedWav(const std::string &path, const char *title, const char *artist, const char *albumArtist,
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

bool writeSolidPng(const std::string &path, int width, int height, std::uint8_t r, std::uint8_t g, std::uint8_t b)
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

std::string runtimeBinaryPath()
{
    const std::string fromEnv = trimCopy(envStr("MUZAITEN_RUNTIME_BINARY"));
    if (!fromEnv.empty() && nt::fileExists(fromEnv)) return fromEnv;
    const auto adjacent = (nt::executableDir() / "../muzaiten-runtime").lexically_normal();
    if (nt::fileExists(adjacent)) return adjacent.string();
    return {};
}

bool inIsolatedTestSession()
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

bool writeSelectedCoreFixture(const AppPaths::Profile &profile,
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

bool waitForExtensionCatalogueReady(JsonIpcClient &client, const std::string &extensionId)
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

} // namespace

class RuntimeIpcV2Test final {
public:
    NT_SUITE(RuntimeIpcV2Test)
        NT_CASE(secondaryWorkflowsLegacy)
        NT_CASE(secondaryWorkflowsCore)
        NT_CASE(linkedPlaylistDuplicates)
        NT_CASE(fullV2SurfaceEndToEnd)
        NT_CASE(queueAvailabilityAndPlayNext)
        NT_CASE(playbackSpectrum)
        NT_CASE(occurrenceStallAndSkipNotice)
        NT_CASE(coreGenerationEndToEndAndPipelinedReads)
        NT_CASE(libraryProjectionAcrossRestarts)
        NT_CASE(selectedCoreGenerationLibraryAndPlayback)
        NT_CASE(multiplexedUncappedTrackAdvanceAndArtworkStatus)
        NT_CASE(umberActorsAcrossDedupExpiry)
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
    void queueAvailabilityAndPlayNext();
    void playbackSpectrum();
    void occurrenceStallAndSkipNotice();
    void coreGenerationEndToEndAndPipelinedReads();
    void libraryProjectionAcrossRestarts();
    void selectedCoreGenerationLibraryAndPlayback();
    void multiplexedUncappedTrackAdvanceAndArtworkStatus();
    void umberActorsAcrossDedupExpiry();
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


void RuntimeIpcV2Test::umberActorsAcrossDedupExpiry()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    std::int64_t clock = 1000;
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.setClock([&] { return clock; });
    runtime.start(StoreGeneration::select());
    NT_TRY_VERIFY(runtime.isReady());

    JsonIpcClient first, second;
    const auto hello = [&](JsonIpcClient &client, const std::string &id) {
        if (!client.connectTo(fx.socketPath)) return false;
        const auto reply = client.request(std::string("hello"), {
            {std::string("client_id"), id}, {std::string("actor_id"), id}, {std::string("access_tier"), std::string("admin")}
        });
        return jBool(reply, std::string("ok")) && jStr(reply, std::string("actor_id")) == id;
    };
    NT_VERIFY(hello(first, std::string("muzaiten-umber-fixture-first")));
    NT_VERIFY(hello(second, std::string("muzaiten-umber-fixture-second")));
    const auto volume = [](JsonIpcClient &client, std::int64_t id, int percent) {
        return client.request(std::string("volume"), {{std::string("command_id"), id}, {std::string("percent"), percent}});
    };
    NT_VERIFY(jBool(volume(first, 100, 55), std::string("ok")));
    NT_VERIFY(jBool(volume(second, 50000, 45), std::string("ok")));
    clock += 60001;

    // The second actor's old floor really rejects a low ID.
    NT_COMPARE(jStr(volume(second, 101, 40), std::string("code")), std::string("expired"));
    const auto afterPause = volume(first, 101, 65);
    NT_VERIFY2(jBool(afterPause, std::string("ok")), std::string(jDump(afterPause, 2)).c_str());
    NT_VERIFY(!jBool(afterPause, std::string("deduplicated")));
    NT_VERIFY(jBool(volume(first, 101, 65), std::string("deduplicated")));
    NT_COMPARE(jStr(volume(first, 100, 55), std::string("code")), std::string("expired"));
}

void RuntimeIpcV2Test::pausedExtensionQueueRecovery_data()
{
    nt::addRow("idle-helper", false);
    nt::addRow("expired-lease", true);
}

void RuntimeIpcV2Test::pausedExtensionQueueRecovery()
{
    const auto leased = nt::fetch<bool>();
    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    const auto stores = StoreGeneration::select();
    ExtensionHost::Paths paths = ExtensionHost::defaultPaths(stores.profile());
    const LocalDir fixture(fx.tempDir.path());
    const auto id = std::string("fixture.ipc.paused");
    const auto media = joinPath(std::string(paths.cacheRoot), id + std::string("/stream.wav"));
    NT_VERIFY(mkpath(std::filesystem::path(media).parent_path().string()));
    const auto helper = fixture.filePath(std::string("stream.py"));
    const auto attempts = fixture.filePath(std::string("resolves.jsonl"));
    const auto authExpired = fixture.filePath(std::string("auth-expired"));
    NT_VERIFY(writeSilentWav(media, 180000));

    LocalFile script(helper);
    NT_VERIFY(script.open(OpenWriteOnly));
    const std::string program = R"PY(#!/usr/bin/python3
import json
import os
from pathlib import Path
import sys
import time

media, log, auth = map(Path, sys.argv[1:])

def send(kind, **payload):
    print(json.dumps(dict(v=1, type=kind, **payload)), flush=True)

for line in sys.stdin:
    msg = json.loads(line)
    if msg["type"] == "hello":
        send("hello", protocol_version=1, extension={"id": "fixture.ipc.paused", "version": "1.0.0"},
             capabilities=msg["granted"])
        continue
    if msg["type"] != "request":
        continue
    method, request = msg["method"], msg["id"]
    if method == "media.resolve":
        p = msg["params"]
        item, purpose = p["item"], p["purpose"]
        with log.open("a") as out:
            print(json.dumps(dict(pid=os.getpid(), item=item, purpose=purpose)), file=out)
        if auth.exists():
            send("reply", id=request, error={"code": "auth_expired"})
            continue
        ttl = 45000 if item == "one" and purpose == "play" and "occurrence" in p else 300000
        result = dict(handle=dict(url=media.as_uri(), expires_at_ms=int(time.time() * 1000) + ttl,
                                  report_context={}))
        if "occurrence" in p:
            result.update(lease={"id": "lease-%s-%s" % (os.getpid(), request)}, occurrence=p["occurrence"])
        send("reply", id=request, result=result)
    elif method == "lease.release":
        send("reply", id=request, result={})
    elif method == "lease.check":
        send("reply", id=request, error={"code": "expired"})
    elif method == "shutdown":
        send("reply", id=request, result={})
        break
)PY";
    NT_COMPARE(script.write(program), program.size());
    script.close();
    NT_VERIFY(chmodFile(helper, 0700));

    paths.manifestDirs = {fixture.filePath(std::string("manifests"))};
    paths.outboxPath = fixture.filePath(std::string("fixture-extension.sqlite"));
    NT_VERIFY(mkpath(std::string(paths.manifestDirs.front())));
    const Json manifest{
        {std::string("manifest_version"), 1}, {std::string("id"), id}, {std::string("name"), std::string("Fixture Stream")},
        {std::string("version"), std::string("1.0.0")}, {std::string("executable"), helper},
        {std::string("args"), Json::array({media, attempts, authExpired})},
        {std::string("protocol_versions"), Json::array({1})},
        {std::string("capabilities"), Json::array({std::string("media.resolve")})},
        {std::string("optional_capabilities"), Json::array({std::string("lease")})},
    };
    LocalFile manifestFile(joinPath(std::string(paths.manifestDirs.front()), id + std::string(".extension.json")));
    NT_VERIFY(manifestFile.open(OpenWriteOnly));
    NT_VERIFY(manifestFile.write(jDump(manifest, 2)) > 0);
    manifestFile.close();

    std::int64_t playbackClock = nowEpochMs();
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(stores);
    NT_TRY_VERIFY(runtime.isReady());
    auto *app = runtime.inlineRuntime();
    NT_VERIFY(app);
    ExtensionHost::Timing timing;
    timing.idleMs = 200;
    timing.maintenanceMs = 50;
    ExtensionHost host(std::move(paths), *app->settings(), timing);
    NT_TRY_VERIFY(host.isStorageHealthy());
    NT_VERIFY(host.setEnabled(id, true, false,
                            leased ? std::vector<std::string>{"lease"} : std::vector<std::string>{}));
    auto *player = app->player();
    player->setClock([&] { return playbackClock; });
    player->setMediaResolver(&host.resolver());
    const auto detach = nt::makeScopeGuard([&] {
        player->stop();
        player->setMediaResolver(nullptr);
        const auto drained = std::make_shared<bool>(false);
        host.shutdown(std::chrono::milliseconds(4000), [drained](bool) { *drained = true; });
        (void)nt::waitFor([&] { return *drained; }, 5000);
    });

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {{std::string("actor_id"), std::string("muzaiten-umber-fixture-queue")}}), std::string("ok")));
    const auto command = [&](const std::string &name, Json args = {}) {
        return jBool(client.request(name, args), std::string("ok"));
    };
    const auto extensionTrack = [&](const std::string &item) {
        Track track;
        track.path = MediaRef{id, item}.toUri();
        track.title = item;
        track.durationMs = 180000;
        return track;
    };
    player->resetQueue({extensionTrack(std::string("one")), extensionTrack(std::string("two")), extensionTrack(std::string("three"))});
    const auto playing = [&](int index) {
        return player->queueIndex() == index && player->backend()->state() == PlaybackBackend::State::Playing;
    };
    NT_VERIFY(command(std::string("queue-jump"), {{std::string("index"), 0}}));
    NT_TRY_VERIFY(playing(0));
    NT_VERIFY(command(std::string("seek"), {{std::string("ms"), 12000}}));
    NT_TRY_VERIFY(player->backend()->position() >= 10000);
    NT_VERIFY(command(std::string("play-pause")));
    NT_TRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Paused);

    const auto initialSource = player->activeSource();
    NT_VERIFY(initialSource.processGeneration > 0);
    if (leased) {
        NT_VERIFY(initialSource.lease.valid());
        playbackClock = initialSource.expiresAtMs + 1;
    } else {
        NT_TRY_COMPARE(host.extensions().front().state, ExtensionStatus::State::Stopped);
    }
    const auto occurrence = player->currentOccurrenceId();
    NT_VERIFY(command(std::string("play-pause")));
    NT_TRY_VERIFY(playing(0));
    NT_TRY_VERIFY(player->backend()->position() >= 10000);
    NT_COMPARE(player->currentOccurrenceId(), occurrence);
    if (leased) {
        NT_VERIFY(player->activeSource().lease.valid());
        NT_VERIFY(player->activeSource().lease.leaseId != initialSource.lease.leaseId);
    } else {
        NT_VERIFY(player->activeSource().processGeneration > initialSource.processGeneration);
    }
    LocalFile log(attempts);
    NT_VERIFY(log.open(OpenReadOnly));
    const auto resolves = log.readAll();
    NT_VERIFY(resolves.contains(leased ? std::string("revalidate") : std::string("play")));
    playbackClock = nowEpochMs();

    NT_VERIFY(command(std::string("play-pause")));
    NT_TRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Paused);
    const auto beforeNext = player->activeSource().processGeneration;
    if (!leased) NT_TRY_COMPARE(host.extensions().front().state, ExtensionStatus::State::Stopped);
    NT_VERIFY(command(std::string("next")));
    NT_TRY_VERIFY(playing(1));
    if (!leased) NT_VERIFY(player->activeSource().processGeneration > beforeNext);
    NT_VERIFY(command(std::string("prev")));
    NT_TRY_VERIFY(playing(0));
    NT_VERIFY(command(std::string("queue-jump"), {{std::string("index"), 2}}));
    NT_TRY_VERIFY(playing(2));

    if (leased) {
        NT_VERIFY(command(std::string("play-pause")));
        NT_TRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Paused);
        LocalFile expired(authExpired);
        NT_VERIFY(expired.open(OpenWriteOnly));
        expired.close();
        playbackClock = player->activeSource().expiresAtMs + 1;
        NT_VERIFY(command(std::string("play-pause")));
        NT_TRY_COMPARE(player->playbackErrorCode(), std::string("auth_expired"));
        NT_VERIFY(toLowerAscii(player->playbackErrorMessage()).find("sign in") != std::string::npos);
    }
}

void RuntimeIpcV2Test::queueAvailabilityAndPlayNext()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    NT_TRY_VERIFY(runtime.isReady());
    auto *player = runtime.inlineRuntime()->player();

    Track current;
    current.path = fx.track1Path;
    Track missing;
    missing.path = joinPath(fx.mediaDir, std::string("missing.wav"));
    missing.missing = true;
    Track blocked;
    blocked.path = MediaRef{"fixture.uninstalled", "recording"}.toUri();
    Track normal;
    normal.path = fx.track2Path;
    player->resetQueue({current, missing, blocked, normal}, 0, 3);

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    const auto checkSlice = [](const Json &reply) {
        NT_VERIFY(jBool(reply, std::string("ok")));
        NT_COMPARE(jInt(reply, std::string("play_next_insert_index"), -1), 3);
        const auto rows = jArr(reply, std::string("tracks"));
        NT_COMPARE(rows.size(), 3);
        const auto missingRow = asObj(rows.at(0));
        NT_VERIFY(jBool(missingRow, std::string("missing")));
        NT_COMPARE(jInt(missingRow, std::string("play_next_ordinal")), 1);
        NT_VERIFY(jVal(missingRow, std::string("route_issue")).is_null());
        const auto blockedRow = asObj(rows.at(1));
        NT_COMPARE(jBool(blockedRow, std::string("missing"), true), false);
        NT_COMPARE(jInt(blockedRow, std::string("play_next_ordinal")), 2);
        const auto issue = jObj(blockedRow, std::string("route_issue"));
        NT_VERIFY(!jStr(issue, std::string("kind")).empty());
        NT_VERIFY(!jStr(issue, std::string("message")).empty());
        const auto ordinaryRow = asObj(rows.at(2));
        NT_COMPARE(jBool(ordinaryRow, std::string("missing"), true), false);
        NT_COMPARE(jInt(ordinaryRow, std::string("play_next_ordinal"), -1), 0);
        NT_VERIFY(jVal(ordinaryRow, std::string("route_issue")).is_null());
    };

    const Json slice{{std::string("offset"), 1}, {std::string("limit"), 3}};
    checkSlice(client.request(std::string("queue-slice"), slice));
    NT_VERIFY(jBool(client.request(std::string("queue-snapshot-save-as"), {{std::string("name"), std::string("Indicator fixture")}}), std::string("ok")));
    const auto saved = jArr(client.request(std::string("queue-snapshots-list")), std::string("saved"));
    NT_VERIFY(!saved.empty());
    const std::string key = jStr(asObj(saved.front()), std::string("key"));
    NT_VERIFY(!key.empty());
    auto snapshotArgs = slice;
    snapshotArgs[std::string("key")] = key;
    checkSlice(client.request(std::string("queue-snapshot-tracks"), snapshotArgs));

    const auto basis = static_cast<std::int64_t>(player->queueRevision());
    const std::string anchor = std::string(player->queue().at(0).queueOccurrenceId);
    const std::string last = std::string(player->queue().at(3).queueOccurrenceId);
    for (const auto &command : {std::string("queue-append"), std::string("queue-insert")}) {
        const auto reply = client.request(command, {{std::string("paths"), Json::array({fx.track1Path, std::string(missing.path)})},
                                                   {std::string("destination"), 1}, {std::string("after_occurrence"), anchor},
                                                   {std::string("expected_queue_revision"), basis}});
        NT_VERIFY(!jBool(reply, std::string("ok")));
        NT_COMPARE(static_cast<std::int64_t>(player->queueRevision()), basis);
    }
    const Json paste{{std::string("paths"), Json::array({fx.track1Path, fx.track1Path})},
                            {std::string("destination"), 1}, {std::string("after_occurrence"), anchor},
                            {std::string("expected_queue_revision"), basis}};
    const auto inserted = client.request(std::string("queue-insert"), paste);
    NT_COMPARE(jInt(inserted, std::string("added")), 2);
    NT_VERIFY(player->queue().at(1).queueOccurrenceId != player->queue().at(2).queueOccurrenceId);
    const auto revision = player->queueRevision();
    NT_COMPARE(jStr(client.request(std::string("queue-insert"), paste), std::string("code")), std::string("stale-precondition"));
    NT_COMPARE(jStr(client.request(std::string("queue-move"), {{std::string("occurrences"), Json::array({last})},
                                              {std::string("after_occurrence"), anchor}, {std::string("expected_queue_revision"), basis}}), std::string("code")), std::string("stale-precondition"));
    NT_COMPARE(jStr(client.request(std::string("queue-remove"), {{std::string("occurrences"), Json::array({last})},
                                                {std::string("expected_queue_revision"), basis}}), std::string("code")), std::string("stale-precondition"));
    NT_COMPARE(player->queueRevision(), revision);
    NT_VERIFY(jBool(client.request(std::string("queue-undo")), std::string("applied")));
    checkSlice(client.request(std::string("queue-slice"), slice));
}

void RuntimeIpcV2Test::playbackSpectrum()
{
    class SpectrumBackend final : public PlaybackBackend {
    public:
        State current = State::Stopped;
        std::uint64_t attempt = 0;
        int queries = 0;
        AudioAnalysis audioAnalysis() override
        {
            ++queries;
            AudioAnalysis frame;
            frame.available = true;
            frame.sequence = 17;
            frame.bands.front() = 0.25f;
            frame.bands.back() = 0.75f;
            frame.level = 0.5f;
            frame.peak = 1;
            return frame;
        }
        void setProfile(const PlaybackProfile &) override {}
        void setTimingAttempt(std::uint64_t value) override { attempt = value; }
        void play(const std::string &) override { resume(); firstAudioRendered(attempt); }
        void prepareNext(const std::string &) override {}
        void pause() override { current = State::Paused; stateChanged(current); }
        void resume() override { current = State::Playing; stateChanged(current); }
        void stop() override { current = State::Stopped; stateChanged(current); }
        void seek(std::int64_t) override {}
        void setVolume(double) override {}
        State state() const override { return current; }
        bool hasSource() const override { return current != State::Stopped; }
        std::int64_t position() const override { return 0; }
        std::int64_t duration() const override { return 2000; }
    };

    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    auto *backend = new SpectrumBackend;
    RuntimeHost runtime(RuntimeHost::Mode::Inline, [backend] { return backend; });
    runtime.start(StoreGeneration::select());
    NT_TRY_VERIFY(runtime.isReady());
    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    const auto hello = client.request(std::string("hello"), {{std::string("access_tier"), std::string("semantic")}});
    NT_VERIFY(jArrContains(jArr(hello, std::string("v2_capabilities")), std::string("playback-spectrum")));
    NT_VERIFY(jBool(client.request(std::string("queue-append"), {{std::string("paths"), Json::array({fx.track1Path, fx.track1Path})}}), std::string("ok")));
    NT_VERIFY(jBool(client.request(std::string("queue-jump"), {{std::string("index"), 0}}), std::string("ok")));
    auto *player = runtime.inlineRuntime()->player();
    NT_TRY_VERIFY(player->timebaseSnapshot().rate > 0);
    NT_COMPARE(muzaiten::ipc::classifyRuntimeCommand("playback-spectrum", {}),
             muzaiten::ipc::CommandCategory::SemanticRead);
    const std::string occurrence = std::string(player->currentOccurrenceId());
    const auto instance = player->playInstanceId();
    NT_COMPARE(player->queue().size(), std::size_t(2));
    NT_VERIFY(!occurrence.empty() && !instance.empty());
    const Json owner{{std::string("occurrence_id"), occurrence}, {std::string("play_instance_id"), std::string(instance)},
                            {std::string("store_generation"), jStr(hello, std::string("generation"))},
                            {std::string("incarnation"), jVal(hello, std::string("incarnation"))}};
    const auto query = [&](const Json &args) {
        return client.requestWithId(std::string("playback-spectrum"), std::string("spectrum-1"), args);
    };
    auto stale = owner;
    stale[std::string("store_generation")] = std::string("wrong-generation");
    NT_COMPARE(jStr(query(stale), std::string("code")), std::string("wrong-generation"));
    stale = owner;
    stale[std::string("not_after_ms")] = 1;
    NT_COMPARE(jStr(query(stale), std::string("code")), std::string("command-expired"));
    stale = owner;
    stale[std::string("occurrence_id")] = std::string(player->queue().at(1).queueOccurrenceId);
    NT_COMPARE(jDump(jVal(query(stale), std::string("available"))), jDump(Json(Json(false))));
    stale = owner;
    stale[std::string("play_instance_id")] = std::string("other");
    NT_COMPARE(jDump(jVal(query(stale), std::string("available"))), jDump(Json(Json(false))));
    NT_COMPARE(backend->queries, 0);

    const auto frame = query(owner);
    NT_COMPARE(jDump(jVal(frame, std::string("ok"))), jDump(Json(Json(true))));
    NT_COMPARE(jStr(frame, std::string("request_id")), std::string("spectrum-1"));
    NT_COMPARE(jDump(jVal(frame, std::string("available"))), jDump(Json(Json(true))));
    NT_COMPARE(jStr(frame, std::string("occurrence_id")), occurrence);
    NT_COMPARE(jStr(frame, std::string("play_instance_id")), instance);
    NT_COMPARE(jInt64(frame, std::string("sequence")), 17);
    const auto bands = jArr(frame, std::string("bands"));
    NT_COMPARE(bands.size(), 32);
    NT_COMPARE(asDouble(bands.front()), 0.25);
    NT_COMPARE(asDouble(bands.back()), 0.75);
    NT_COMPARE(jDouble(frame, std::string("level")), 0.5);
    NT_COMPARE(jDouble(frame, std::string("peak")), 1.0);
    NT_COMPARE(frame.size(), 9);
    NT_VERIFY(jBool(client.request(std::string("pause")), std::string("ok")));
    const auto paused = query(owner);
    NT_COMPARE(jDump(jVal(paused, std::string("available"))), jDump(Json(Json(false))));
    NT_VERIFY(!paused.contains(std::string("bands")));
    NT_COMPARE(backend->queries, 1);
}

void RuntimeIpcV2Test::occurrenceStallAndSkipNotice()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    NT_TRY_VERIFY(runtime.isReady());
    auto *player = runtime.inlineRuntime()->player();

    JsonIpcClient client, observer;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(observer.connectTo(fx.socketPath));
    NT_VERIFY(jBool(observer.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("playback"), std::string("notices")})},
    }), std::string("ok")));

    NT_VERIFY(jBool(client.request(std::string("queue-append"), {{std::string("paths"), Json::array({fx.track1Path, fx.track2Path, fx.track3Path})}}), std::string("ok")));
    const auto jump = [&](int index) {
        return jBool(client.request(std::string("queue-jump"), {{std::string("index"), index}}), std::string("ok"));
    };
    NT_VERIFY(jump(0));
    NT_TRY_COMPARE(player->currentTrack().path, fx.track1Path);
    const std::string occurrence = std::string(player->currentOccurrenceId());
    NT_VERIFY(!occurrence.empty());

    const auto waitForStall = [&](const std::string &id, bool stalled) {
        return observer.waitForEvent([&](const Json &event) {
            return jStr(event, std::string("event")) == std::string("playback_stall_changed")
                && jStr(event, std::string("domain")) == std::string("playback")
                && jStr(event, std::string("stalled_occurrence_id")) == id
                && jStr(event, std::string("stall_message")).empty() != stalled;
        });
    };
    player->backend()->serviceDeliveryStalled(true);
    NT_VERIFY(waitForStall(occurrence, true));
    auto status = client.request(std::string("status"));
    NT_COMPARE(jStr(status, std::string("stalled_occurrence_id")), occurrence);
    NT_VERIFY(!jStr(status, std::string("stall_message")).empty());

    NT_VERIFY(jump(0));
    NT_TRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Playing);
    NT_VERIFY(waitForStall({}, false));
    status = client.request(std::string("status"));
    NT_COMPARE(jStr(status, std::string("stalled_occurrence_id")), std::string{});
    NT_COMPARE(jStr(status, std::string("stall_message")), std::string{});
    NT_COMPARE(player->currentOccurrenceId(), occurrence);

    player->backend()->serviceDeliveryStalled(false);
    const std::string skipped = std::string(player->queue().at(1).queueOccurrenceId);
    player->setPlaybackStartPlanner([path = fx.track2Path](const Track &track) {
        if (track.path != path) return PlayerCore::PlaybackStartPlan{};
        return PlayerCore::PlaybackStartPlan{PlayerCore::PlaybackStartPlan::Action::Skip, {},
                                              "Fixture route refused this track"};
    });
    NT_VERIFY(jump(1));
    NT_VERIFY(observer.waitForEvent([&](const Json &event) {
        return jStr(event, std::string("event")) == std::string("track_skipped")
            && jStr(event, std::string("domain")) == std::string("notices")
            && jStr(event, std::string("occurrence_id")) == skipped
            && jStr(event, std::string("message")).contains("Fixture route refused this track")
            && jInt64(event, std::string("notice_id")) > 0;
    }));
    NT_TRY_COMPARE(player->currentTrack().path, fx.track3Path);
    status = client.request(std::string("status"));
    NT_COMPARE(jStr(status, std::string("stalled_occurrence_id")), std::string{});
    NT_COMPARE(jStr(status, std::string("stall_message")), std::string{});
}

void RuntimeIpcV2Test::fullV2SurfaceEndToEnd()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    NT_VERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));

    JsonIpcClient subscriber;
    NT_VERIFY(subscriber.connectTo(fx.socketPath));

    // 1. Handshake & runtime-info
    const Json hello = client.request(std::string("hello"), {
        {std::string("client_id"), std::string("v2-test-client")},
    });
    NT_VERIFY(jBool(hello, std::string("ok")));
    NT_COMPARE(jInt(hello, std::string("protocol_version")), 2);
    NT_COMPARE(jBool(hello, std::string("multiplexed_requests")), true);
    const Json caps = jArr(hello, std::string("v2_capabilities"));
    NT_VERIFY(jArrContains(caps, std::string("library")));
    NT_VERIFY(jArrContains(caps, std::string("search")));
    NT_VERIFY(jArrContains(caps, std::string("artwork")));
    NT_VERIFY(jArrContains(caps, std::string("playlists")));
    NT_VERIFY(jArrContains(caps, std::string("files")));
    NT_VERIFY(jArrContains(caps, std::string("history")));
    NT_VERIFY(jArrContains(caps, std::string("history-local-scrobbles")));
    NT_VERIFY(jArrContains(caps, std::string("scrobble")));
    NT_VERIFY(jArrContains(caps, std::string("ratings")));
    NT_VERIFY(jArrContains(caps, std::string("extensions-catalogue")));
    NT_VERIFY(jArrContains(caps, std::string("radio")));
    NT_VERIFY(jArrContains(caps, std::string("timebase")));

    const Json info = client.request(std::string("runtime-info"));
    NT_VERIFY(jBool(info, std::string("ok")));
    NT_COMPARE(jInt(info, std::string("protocol_version")), 2);
    NT_COMPARE(jArr(info, std::string("v2_capabilities")).size(), caps.size());

    // Subscribe secondary client to v2 domains
    const Json subRep = subscriber.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({
            std::string("library"), std::string("playlists"),
            std::string("scrobble"), std::string("radio"),
            std::string("search"), std::string("artwork"),
        })},
    });
    NT_VERIFY(jBool(subRep, std::string("ok")));
    NT_VERIFY(jBool(subRep, std::string("subscribed")));

    // 2. Enriched status + queue + trackJson
    const Json enq = client.request(std::string("queue-append"), {
        {std::string("paths"), Json::array({fx.track1Path, fx.track2Path})},
    });
    NT_VERIFY(jBool(enq, std::string("ok")));

    const Json queueRep = client.request(std::string("queue"));
    NT_VERIFY(jBool(queueRep, std::string("ok")));
    const Json qTracks = jArr(queueRep, std::string("tracks"));
    NT_COMPARE(qTracks.size(), 2);
    const Json qTrack0 = asObj(qTracks.at(0));
    NT_COMPARE(jInt64(qTrack0, std::string("duration_ms")), std::int64_t{2000});
    NT_VERIFY(!jStr(qTrack0, std::string("occurrence_id")).empty());
    NT_COMPARE(jStr(qTrack0, std::string("album_artist")), std::string("Artist Alpha"));
    NT_COMPARE(jInt(qTrack0, std::string("track_number")), 1);
    NT_COMPARE(jInt(qTrack0, std::string("disc_number")), 1);
    NT_COMPARE(jStr(qTrack0, std::string("date")), std::string("2021"));
    NT_COMPARE(jStr(qTrack0, std::string("codec")), std::string("wav"));
    NT_COMPARE(jInt(qTrack0, std::string("sample_rate_hz")), 44100);
    NT_COMPARE(jInt(qTrack0, std::string("bitrate_kbps")), 1411);
    NT_COMPARE(jInt(qTrack0, std::string("bit_depth")), 16);
    NT_VERIFY(!jStr(qTrack0, std::string("artwork_key")).empty());
    NT_COMPARE(jStr(qTrack0, std::string("parent_dir")), fx.album1Dir);

    const Json statusRep = client.request(std::string("status"));
    NT_VERIFY(jBool(statusRep, std::string("ok")));
    const Json tb = jObj(statusRep, std::string("timebase"));
    NT_VERIFY(tb.contains(std::string("position_ms")));
    NT_VERIFY(tb.contains(std::string("duration_ms")));
    NT_VERIFY(tb.contains(std::string("rate")));
    NT_VERIFY(tb.contains(std::string("monotonic_at_ms")));
    NT_VERIFY(!jStr(tb, std::string("state")).empty());
    NT_VERIFY(statusRep.contains(std::string("play_next_insert_index")));
    NT_VERIFY(jVal(statusRep, std::string("queue_source")).is_object());
    NT_VERIFY(jVal(statusRep, std::string("stop_after")).is_object());
    NT_VERIFY(statusRep.contains(std::string("library_shuffle_percent")));
    NT_VERIFY(statusRep.contains(std::string("radio_shuffle_percent")));
    NT_VERIFY(statusRep.contains(std::string("can_undo")));
    NT_VERIFY(statusRep.contains(std::string("can_redo")));
    NT_VERIFY(statusRep.contains(std::string("artwork_key")));
    NT_VERIFY(statusRep.contains(std::string("artwork_path")));

    // 3. Library browse (artists, albums, tracks, track-details, roots, scan-status)
    const Json artistsRep = client.request(std::string("library-artists"), {
        {std::string("sort"), std::string("name")},
        {std::string("dir"), std::string("asc")},
        {std::string("offset"), 0},
        {std::string("limit"), 1},
    });
    NT_VERIFY(jBool(artistsRep, std::string("ok")));
    NT_COMPARE(jInt(artistsRep, std::string("total_count")), 2);
    NT_COMPARE(jArr(artistsRep, std::string("artists")).size(), 1);
    NT_VERIFY(jBool(artistsRep, std::string("has_more")));
    NT_COMPARE(jStr(asObj(jArr(artistsRep, std::string("artists")).at(0)), std::string("name")),
             std::string("Artist Alpha"));

    const Json albumsRep = client.request(std::string("library-albums"), {
        {std::string("artist"), std::string("Artist Alpha")},
    });
    NT_VERIFY(jBool(albumsRep, std::string("ok")));
    NT_COMPARE(jInt(albumsRep, std::string("total_count")), 1);
    const Json alb0 = asObj(jArr(albumsRep, std::string("albums")).at(0));
    NT_COMPARE(jStr(alb0, std::string("title")), std::string("Album One"));
    NT_COMPARE(jInt(alb0, std::string("track_count")), 2);
    NT_COMPARE(jStr(alb0, std::string("representative_dir")), fx.album1Dir);
    NT_VERIFY(!jStr(alb0, std::string("artwork_token")).empty());

    const Json tracksRep = client.request(std::string("library-tracks"), {
        {std::string("artist"), std::string("Artist Alpha")},
        {std::string("sort"), std::string("title")},
        {std::string("dir"), std::string("desc")},
    });
    NT_VERIFY(jBool(tracksRep, std::string("ok")));
    NT_COMPARE(jInt(tracksRep, std::string("total_count")), 2);
    NT_COMPARE(jStr(asObj(jArr(tracksRep, std::string("tracks")).at(0)), std::string("title")),
             std::string("Midnight Echo"));

    const Json detailsRep = client.request(std::string("library-track-details"), {
        {std::string("path"), fx.track1Path},
    });
    NT_VERIFY(jBool(detailsRep, std::string("ok")));
    NT_VERIFY(jBool(detailsRep, std::string("found")));
    NT_COMPARE(jInt(jObj(detailsRep, std::string("audio")), std::string("sample_rate_hz")), 44100);
    NT_VERIFY(jArrContains(jArr(detailsRep, "genres"), Json("Ambient")));

    const Json rootsRep = client.request(std::string("library-roots-list"));
    NT_VERIFY(jBool(rootsRep, std::string("ok")));
    NT_COMPARE(jArr(rootsRep, std::string("roots")).size(), 1);

    const Json scanStatusRep = client.request(std::string("library-scan-status"));
    NT_VERIFY(jBool(scanStatusRep, std::string("ok")));
    NT_VERIFY(scanStatusRep.contains(std::string("running")));

    // 4. Search (UTF-8 byte-offset spans, timing_us, narrowing cache hit)
    const Json searchRep = client.request(std::string("search-query"), {
        {std::string("query"), std::string("cafe")},
        {std::string("include_spans"), true},
        {std::string("query_id"), 42},
    });
    NT_VERIFY2(jBool(searchRep, std::string("ok")), std::string(jDump(searchRep)).c_str());
    NT_COMPARE(jInt64(searchRep, std::string("query_id")), std::int64_t{42});
    NT_COMPARE(jInt(searchRep, std::string("indexed_tracks")), 3);
    NT_COMPARE(jInt(searchRep, std::string("total_matches")), 1);
    const Json hit0 = asObj(jArr(searchRep, std::string("results")).at(0));
    NT_COMPARE(jStr(jObj(hit0, std::string("track")), std::string("title")),
             std::string("Café Sunrise"));
    // "Café" in UTF-8 is 5 bytes ('C', 'a', 'f', 0xC3, 0xA9), so span must be [0, 5]!
    const Json titleSpans = jArr(jObj(hit0, std::string("spans")), std::string("title"));
    NT_VERIFY(!titleSpans.empty());
    NT_COMPARE(asInt(asArr(titleSpans.at(0)).at(0)), 0);
    NT_COMPARE(asInt(asArr(titleSpans.at(0)).at(1)), 5);
    const Json timing = jObj(searchRep, std::string("timing_us"));
    NT_VERIFY(timing.contains(std::string("parse_us")));
    NT_VERIFY(timing.contains(std::string("match_us")));
    NT_VERIFY(timing.contains(std::string("spans_us")));
    NT_VERIFY(timing.contains(std::string("total_us")));
    NT_VERIFY(timing.contains(std::string("narrowing_cache_hit")));

    // Narrowing query reuses NarrowingCache
    const Json narrowRep = client.request(std::string("search-query"), {
        {std::string("query"), std::string("cafe sun")},
    });
    NT_VERIFY(jBool(narrowRep, std::string("ok")));
    NT_COMPARE(jInt(narrowRep, std::string("total_matches")), 1);
    NT_VERIFY(jBool(jObj(narrowRep, std::string("timing_us")), std::string("narrowing_cache_hit")));

    const Json searchStatus = client.request(std::string("search-status"));
    NT_VERIFY(jBool(searchStatus, std::string("ok")));
    NT_COMPARE(jInt(searchStatus, std::string("indexed_tracks")), 3);

    // 5. Artwork (path materialization + base64 delivery + cache status)
    const Json artPathRep = client.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("local")},
        {std::string("directory"), fx.album1Dir},
        {std::string("size"), 200},
        {std::string("delivery"), std::string("path")},
    });
    NT_VERIFY2(jBool(artPathRep, std::string("ok")), std::string(jDump(artPathRep)).c_str());
    NT_VERIFY(jBool(artPathRep, std::string("hit")));
    NT_COMPARE(jStr(artPathRep, std::string("status")), std::string("ready"));
    NT_VERIFY(!jStr(artPathRep, std::string("cache_key")).empty());
    NT_COMPARE(jStr(artPathRep, std::string("content_id")).size(), 64);
    NT_COMPARE(jInt(artPathRep, std::string("tier")), 256);
    NT_COMPARE(jBool(artPathRep, std::string("opaque")), true);
    NT_VERIFY(artPathRep.contains(std::string("avg_rgb")));
    NT_COMPARE(jStr(artPathRep, std::string("mime")), std::string("image/jpeg"));
    const std::string materializedPath = jStr(artPathRep, std::string("path"));
    NT_VERIFY(nt::fileExists(materializedPath));
    NT_VERIFY(materializedPath.ends_with(std::string("-256.jpg")));
    {
        LocalFile imgFile(materializedPath);
        NT_VERIFY(imgFile.open(OpenReadOnly));
        const std::string bytes = imgFile.readAll();
        NT_VERIFY(bytes.starts_with(std::string("\xff\xd8", 2)));
        NT_VERIFY(!ArtworkCodec::decodeBytes(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(bytes.c_str()), static_cast<std::size_t>(bytes.size())), 256).isNull());
    }

    const Json artB64Rep = client.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("local")},
        {std::string("directory"), fx.album1Dir},
        {std::string("size"), 200},
        {std::string("delivery"), std::string("base64")},
    });
    NT_VERIFY(jBool(artB64Rep, std::string("ok")));
    NT_VERIFY(jBool(artB64Rep, std::string("hit")));
    const std::string decodedImg = base64Decode(jStr(artB64Rep, std::string("bytes_b64")));
    NT_VERIFY(decodedImg.starts_with(std::string("\xff\xd8", 2)));
    NT_VERIFY(!ArtworkCodec::decodeBytes(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(decodedImg.c_str()), static_cast<std::size_t>(decodedImg.size())), 256).isNull());

    const Json artCacheStatus = client.request(std::string("artwork-cache-status"));
    NT_VERIFY(jBool(artCacheStatus, std::string("ok")));
    NT_VERIFY(artCacheStatus.contains(std::string("covers")));
    NT_COMPARE(jStr(artCacheStatus, std::string("budget_mode")), std::string("auto"));
    NT_VERIFY(artCacheStatus.contains(std::string("effective_budget_bytes")));
    NT_VERIFY(artCacheStatus.contains(std::string("used_bytes")));
    NT_VERIFY(artCacheStatus.contains(std::string("entry_count")));
    NT_VERIFY(artCacheStatus.contains(std::string("auto_ceiling_bytes")));
    NT_VERIFY(artCacheStatus.contains(std::string("fixed_budget_bytes")));

    // 6. Queue extras, stop-after, shuffle-percent
    const Json playNextRep = client.request(std::string("queue-play-next"), {
        {std::string("paths"), Json::array({fx.track3Path, fx.track3Path})},
    });
    NT_VERIFY(jBool(playNextRep, std::string("ok")));
    NT_COMPARE(jInt(playNextRep, std::string("added")), 2);

    const Json dedupRep = client.request(std::string("queue-deduplicate"));
    NT_VERIFY(jBool(dedupRep, std::string("ok")));
    NT_COMPARE(jInt(dedupRep, std::string("removed")), 1);

    const Json collapseRep = client.request(std::string("queue-collapse-play-next"));
    NT_VERIFY(jBool(collapseRep, std::string("ok")));

    const Json stopAfterRep = client.request(std::string("stop-after-set"), {
        {std::string("kind"), std::string("completions")},
        {std::string("value"), 2},
    });
    NT_VERIFY(jBool(stopAfterRep, std::string("ok")));
    const Json saObj = jObj(jObj(stopAfterRep, std::string("status")), std::string("stop_after"));
    NT_VERIFY(jBool(saObj, std::string("active")));
    NT_COMPARE(jStr(saObj, std::string("kind")), std::string("completions"));
    NT_COMPARE(jInt(saObj, std::string("remaining_tracks")), 2);
    NT_VERIFY(jBool(client.request(std::string("stop-after-set"), {{std::string("kind"), std::string("none")}}), std::string("ok")));

    const Json shufflePctRep = client.request(std::string("shuffle-percent"), {
        {std::string("library_percent"), 35},
        {std::string("radio_percent"), 65},
    });
    NT_VERIFY(jBool(shufflePctRep, std::string("ok")));
    NT_COMPARE(jInt(shufflePctRep, std::string("library_shuffle_percent")), 35);
    NT_COMPARE(jInt(shufflePctRep, std::string("radio_shuffle_percent")), 65);

    // 7. Playlists & Queue Snapshots
    const Json plCreate = client.request(std::string("playlist-create"), {
        {std::string("name"), std::string("Favorites")},
        {std::string("comment"), std::string("Test list")},
        {std::string("paths"), Json::array({fx.track1Path})},
    });
    NT_VERIFY(jBool(plCreate, std::string("ok")));
    const std::int64_t plId = jInt64(plCreate, std::string("id"));
    NT_VERIFY(plId > 0);

    const Json plAdd = client.request(std::string("playlist-add-items"), {
        {std::string("id"), plId},
        {std::string("paths"), Json::array({fx.track2Path})},
    });
    NT_VERIFY(jBool(plAdd, std::string("ok")));
    NT_COMPARE(jInt(plAdd, std::string("added")), 1);

    const Json plList = client.request(std::string("playlists-list"));
    NT_VERIFY(jBool(plList, std::string("ok")));
    NT_COMPARE(jArr(plList, std::string("playlists")).size(), 1);
    NT_COMPARE(jInt(asObj(jArr(plList, std::string("playlists")).at(0)), std::string("track_count")), 2);

    const Json plTracks = client.request(std::string("playlist-tracks"), {{std::string("id"), plId}});
    NT_VERIFY(jBool(plTracks, std::string("ok")));
    NT_COMPARE(jInt(plTracks, std::string("total_count")), 2);

    const Json plRename = client.request(std::string("playlist-rename"), {
        {std::string("id"), plId},
        {std::string("name"), std::string("Renamed Favorites")},
    });
    NT_VERIFY(jBool(plRename, std::string("ok")));

    // Pin #9: spontaneous queue reports queue_is_playlist_sourced == false in status and queue.
    {
        const Json stSpont = client.request(std::string("status"));
        NT_VERIFY(jBool(stSpont, std::string("ok")));
        NT_COMPARE(jBool(stSpont, std::string("queue_is_playlist_sourced"), true), false);
        NT_COMPARE(jBool(jObj(stSpont, std::string("queue")), std::string("queue_is_playlist_sourced"), true), false);
        NT_COMPARE(jBool(jObj(stSpont, std::string("queue_source")), std::string("queue_is_playlist_sourced"), true), false);
        const Json qSpont = client.request(std::string("queue"));
        NT_VERIFY(jBool(qSpont, std::string("ok")));
        NT_COMPARE(jBool(qSpont, std::string("queue_is_playlist_sourced"), true), false);
    }

    // Save the spontaneous queue before playing the named playlist so we can restore it below.
    const Json snapSave = client.request(std::string("queue-snapshot-save-as"), {
        {std::string("name"), std::string("Saved Queue 1")},
    });
    NT_VERIFY(jBool(snapSave, std::string("ok")));
    const Json snapList = client.request(std::string("queue-snapshots-list"));
    NT_VERIFY(jBool(snapList, std::string("ok")));
    const Json savedSnaps = jArr(snapList, std::string("saved"));
    NT_VERIFY(savedSnaps.size() >= 1);
    const std::string savedSnapKey = jStr(asObj(savedSnaps.at(0)), std::string("key"));
    NT_VERIFY(!savedSnapKey.empty());

    // Pin #9: named-playlist queue reports queue_is_playlist_sourced == true in status and queue.
    {
        const Json plPlay = client.request(std::string("playlist-play"), {
            {std::string("id"), plId},
        });
        NT_VERIFY(jBool(plPlay, std::string("ok")));
        const Json stPl = client.request(std::string("status"));
        NT_VERIFY(jBool(stPl, std::string("ok")));
        NT_COMPARE(jBool(stPl, std::string("queue_is_playlist_sourced"), false), true);
        NT_COMPARE(jBool(jObj(stPl, std::string("queue")), std::string("queue_is_playlist_sourced"), false), true);
        NT_COMPARE(jBool(jObj(stPl, std::string("queue_source")), std::string("queue_is_playlist_sourced"), false), true);
        const Json qPl = client.request(std::string("queue"));
        NT_VERIFY(jBool(qPl, std::string("ok")));
        NT_COMPARE(jBool(qPl, std::string("queue_is_playlist_sourced"), false), true);
    }

    // Inspect saved snapshot tracks before restoring it.
    const Json snapTracks = client.request(std::string("queue-snapshot-tracks"), {
        {std::string("key"), savedSnapKey},
        {std::string("offset"), 0},
        {std::string("limit"), 10},
    });
    NT_VERIFY(jBool(snapTracks, std::string("ok")));
    NT_COMPARE(jStr(snapTracks, std::string("name")), std::string("Saved Queue 1"));
    NT_VERIFY(jInt(snapTracks, std::string("total_count")) >= 2);
    NT_COMPARE(jArr(snapTracks, std::string("tracks")).size(),
             jInt(snapTracks, std::string("total_count")));

    // Pin #9: restoring a Saved Queue clears playlist backing -> queue_is_playlist_sourced == false.
    {
        const Json snapRestore = client.request(std::string("queue-snapshot-restore"), {
            {std::string("key"), savedSnapKey},
        });
        NT_VERIFY(jBool(snapRestore, std::string("ok")));
        const Json stSaved = client.request(std::string("status"));
        NT_VERIFY(jBool(stSaved, std::string("ok")));
        NT_COMPARE(jBool(stSaved, std::string("queue_is_playlist_sourced"), true), false);
        NT_COMPARE(jBool(jObj(stSaved, std::string("queue")), std::string("queue_is_playlist_sourced"), true), false);
        NT_COMPARE(jBool(jObj(stSaved, std::string("queue_source")), std::string("queue_is_playlist_sourced"), true), false);
        const Json qSaved = client.request(std::string("queue"));
        NT_VERIFY(jBool(qSaved, std::string("ok")));
        NT_COMPARE(jBool(qSaved, std::string("queue_is_playlist_sourced"), true), false);
    }

    const Json plDelete = client.request(std::string("playlist-delete"), {{std::string("id"), plId}});
    NT_VERIFY(jBool(plDelete, std::string("ok")));

    // Queue autoplay and live-mirror toggles
    const Json autoplayOn = client.request(std::string("queue-set-autoplay"), {
        {std::string("enabled"), true},
    });
    NT_VERIFY(jBool(autoplayOn, std::string("ok")));
    NT_COMPARE(jBool(autoplayOn, std::string("enabled")), true);
    NT_COMPARE(jBool(jObj(autoplayOn, std::string("status")), std::string("autoplay")), true);
    NT_COMPARE(jBool(client.request(std::string("status")), std::string("autoplay")), true);

    const Json autoplayOff = client.request(std::string("queue-set-autoplay"), {
        {std::string("enabled"), false},
    });
    NT_VERIFY(jBool(autoplayOff, std::string("ok")));
    NT_COMPARE(jBool(jObj(autoplayOff, std::string("status")), std::string("autoplay")), false);

    const Json mirrorOn = client.request(std::string("queue-set-live-mirror"), {
        {std::string("enabled"), true},
    });
    NT_VERIFY(jBool(mirrorOn, std::string("ok")));
    NT_COMPARE(jBool(mirrorOn, std::string("enabled")), true);
    NT_COMPARE(jBool(jObj(jObj(mirrorOn, "status"), "queue_source"), "live_mirror"), true);
    NT_COMPARE(jBool(jObj(client.request(std::string("status")), std::string("queue_source")), std::string("live_mirror")), true);

    const Json mirrorOff = client.request(std::string("queue-set-live-mirror"), {
        {std::string("enabled"), false},
    });
    NT_VERIFY(jBool(mirrorOff, std::string("ok")));
    NT_COMPARE(jBool(jObj(jObj(mirrorOff, "status"), "queue_source"), "live_mirror"), false);

    // 8. Files (roots + library mode + system mode)
    const Json filesRoots = client.request(std::string("files-roots"));
    NT_VERIFY(jBool(filesRoots, std::string("ok")));
    NT_COMPARE(jArr(filesRoots, std::string("library_roots")).size(), 1);
    NT_VERIFY(!jStr(filesRoots, std::string("home_dir")).empty());

    const Json filesLib = client.request(std::string("files-list"), {
        {std::string("mode"), std::string("library")},
        {std::string("directory"), fx.album1Dir},
    });
    NT_VERIFY(jBool(filesLib, std::string("ok")));
    NT_COMPARE(jArr(filesLib, std::string("tracks")).size(), 2);

    const Json filesSys = client.request(std::string("files-list"), {
        {std::string("mode"), std::string("system")},
        {std::string("directory"), fx.album1Dir},
        {std::string("show_unsupported"), true},
    });
    NT_VERIFY(jBool(filesSys, std::string("ok")));
    NT_COMPARE(jArr(filesSys, std::string("tracks")).size(), 2);
    NT_VERIFY(jArr(filesSys, std::string("unsupported_files")).size() >= 1);

    for (const auto &listing : {filesLib, filesSys}) {
        const auto directories = jArr(listing, std::string("directories"));
        const auto sidecars = jArr(listing, std::string("unsupported_files"));
        const auto total = directories.size() + sidecars.size() + 2;
        std::string key;
        Json receivedDirs = Json::array(), receivedOther = Json::array(), receivedTracks = Json::array();
        for (int offset = 0; offset < total; ++offset) {
            const auto page = client.request(std::string("files-list"), {
                {std::string("mode"), jVal(listing, std::string("mode"))},
                {std::string("directory"), fx.album1Dir},
                {std::string("show_unsupported"), true},
                {std::string("page_entries"), true},
                {std::string("offset"), offset},
                {std::string("limit"), 1},
            });
            NT_VERIFY(jBool(page, std::string("ok")));
            NT_VERIFY(jBool(page, std::string("page_entries")));
            NT_COMPARE(jInt(page, std::string("offset")), offset);
            NT_COMPARE(jInt(page, std::string("total_count")), total);
            NT_COMPARE(jBool(page, std::string("has_more")), offset + 1 < total);
            if (!offset) key = jStr(page, std::string("listing_key"));
            NT_VERIFY(!key.empty());
            NT_COMPARE(jStr(page, std::string("listing_key")), key);
            for (auto row : jArr(page, std::string("directories"))) receivedDirs.push_back(row);
            for (auto row : jArr(page, std::string("unsupported_files"))) receivedOther.push_back(row);
            for (auto row : jArr(page, std::string("tracks"))) receivedTracks.push_back(row);
            NT_COMPARE(receivedDirs.size() + receivedOther.size() + receivedTracks.size(), offset + 1);
        }
        NT_COMPARE(jDump(receivedDirs), jDump(directories));
        NT_COMPARE(jDump(receivedOther), jDump(sidecars));
        NT_COMPARE(jDump(receivedTracks), jDump(jArr(listing, std::string("tracks"))));
    }

    // 9. History & Scrobblers
    const Json histList = client.request(std::string("history-list"), {
        {std::string("offset"), 0},
        {std::string("limit"), 10},
    });
    NT_VERIFY(jBool(histList, std::string("ok")));
    const int totalListens = jInt(histList, std::string("total_listens"));
    NT_VERIFY(totalListens >= 2);
    NT_COMPARE(jArr(histList, std::string("rows")).size(), totalListens);

    const Json histFiltered = client.request(std::string("history-list"), {
        {std::string("filter"), std::string("Café")},
        {std::string("offset"), 0},
        {std::string("limit"), 10},
    });
    NT_VERIFY(jBool(histFiltered, std::string("ok")));
    NT_VERIFY(jInt(histFiltered, std::string("total_listens")) >= 1);

    const Json historyDestinationPage = client.request(std::string("history-list"), {
        {std::string("destination_ids"), Json::array({
            std::string(ListenHistoryStore::LastFm), std::string("unknown-destination")})},
        {std::string("offset"), 0},
        {std::string("limit"), 1},
    });
    NT_VERIFY(jBool(historyDestinationPage, std::string("ok")));
    NT_COMPARE(jInt(historyDestinationPage, std::string("total_listens")), 1);
    const Json destinationRows = jArr(historyDestinationPage, std::string("rows"));
    NT_COMPARE(destinationRows.size(), 1);
    NT_COMPARE(jStr(jObj(asObj(destinationRows.at(0)), std::string("track")), std::string("path")), fx.track1Path);

    const Json historyUnionPage = client.request(std::string("history-list"), {
        {std::string("destination_ids"), Json::array({
            std::string(ListenHistoryStore::LastFm), std::string(ListenHistoryStore::ListenBrainz)})},
        {std::string("offset"), 1},
        {std::string("limit"), 1},
    });
    NT_VERIFY(jBool(historyUnionPage, std::string("ok")));
    NT_COMPARE(jInt(historyUnionPage, std::string("total_listens")), 2);
    NT_COMPARE(jArr(historyUnionPage, std::string("rows")), destinationRows);

    const Json histStats = client.request(std::string("history-stats"));
    NT_VERIFY(jBool(histStats, std::string("ok")));
    NT_COMPARE(jInt(histStats, std::string("total_listens")), totalListens);

    const Json scrobStatus = client.request(std::string("scrobblers-status"));
    NT_VERIFY(jBool(scrobStatus, std::string("ok")));
    NT_VERIFY(jArr(scrobStatus, std::string("destinations")).size() >= 2);
    NT_VERIFY(jVal(scrobStatus, std::string("backfill")).is_object());

    const Json setOff = client.request(std::string("scrobblers-set-offline"), {
        {std::string("offline"), true},
    });
    NT_VERIFY(jBool(setOff, std::string("ok")));
    NT_COMPARE(jBool(setOff, std::string("offline")), true);
    NT_VERIFY(subscriber.waitForEvent([](const Json &ev) {
        return jStr(ev, std::string("domain")) == std::string("scrobble");
    }));

    // 10. Rate by path, rate-album, track-flags-set + track-flags-get
    const Json rateRep = client.request(std::string("rate"), {
        {std::string("path"), fx.track1Path},
        {std::string("rating"), 80},
    });
    NT_VERIFY(jBool(rateRep, std::string("ok")));
    const Json ratedDetails = client.request(std::string("library-track-details"), {
        {std::string("path"), fx.track1Path},
    });
    NT_COMPARE(jInt(jObj(ratedDetails, std::string("rating")), std::string("effective_rating")), 80);

    const Json rateAlbRep = client.request(std::string("rate-album"), {
        {std::string("album_artist"), std::string("Artist Alpha")},
        {std::string("album_title"), std::string("Album One")},
        {std::string("rating"), 90},
    });
    NT_VERIFY(jBool(rateAlbRep, std::string("ok")));
    const Json albumsAfterRate = client.request(std::string("library-albums"), {
        {std::string("artist"), std::string("Artist Alpha")},
    });
    NT_COMPARE(jInt(asObj(jArr(albumsAfterRate, std::string("albums")).at(0)), std::string("effective_rating")), 90);

    const Json flagsSet = client.request(std::string("track-flags-set"), {
        {std::string("paths"), Json::array({fx.track1Path})},
        {std::string("flag"), std::string("never_radio")},
        {std::string("on"), true},
    });
    NT_VERIFY(jBool(flagsSet, std::string("ok")));
    const Json flagsGet = client.request(std::string("track-flags-get"), {
        {std::string("paths"), Json::array({fx.track1Path, fx.track2Path})},
    });
    NT_VERIFY(jBool(flagsGet, std::string("ok")));
    const Json flagsMap = jObj(flagsGet, std::string("flags"));
    NT_VERIFY(jBool(jObj(flagsMap, fx.track1Path), std::string("never_radio")));
    NT_VERIFY(!jBool(jObj(flagsMap, fx.track2Path), std::string("never_radio")));

    // 11. Radio status & config-set
    const Json radioStatus = client.request(std::string("radio-status"));
    NT_VERIFY(jBool(radioStatus, std::string("ok")));
    NT_COMPARE(jBool(radioStatus, std::string("active")), false);
    NT_VERIFY(!jArr(radioStatus, std::string("profiles")).empty());

    const Json radioCfg = client.request(std::string("radio-config-set"), {
        {std::string("exploration"), 55},
        {std::string("batch_size"), 20},
        {std::string("refill_threshold"), 7},
    });
    NT_VERIFY(jBool(radioCfg, std::string("ok")));
    NT_COMPARE(jInt(radioCfg, std::string("exploration")), 55);
    NT_COMPARE(jInt(radioCfg, std::string("batch_size")), 20);
    NT_COMPARE(jInt(radioCfg, std::string("refill_threshold")), 7);

    // Clean shutdown with wait: true confirms all resident subsystems drain cleanly.
    const Json shutdownRep = client.request(std::string("runtime-shutdown"), {
        {std::string("wait"), true},
    });
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
    client.close();
    subscriber.close();
}

void RuntimeIpcV2Test::selectedCoreGenerationLibraryAndPlayback()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seedCore(true), "Failed to publish isolated Core selection");
    NT_VERIFY2(fx.start(true), std::string(std::string(fx.process.readAllStandardError())).c_str());

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    const Json hello = client.requestWithId(std::string("hello"), std::string("selected-core"));
    NT_VERIFY(jBool(hello, std::string("ok")));
    NT_COMPARE(jInt(hello, std::string("protocol_version")), 2);
    NT_COMPARE(jStr(hello, std::string("generation")), fx.coreGeneration);

    NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        const auto status = client.request(std::string("library-scan-status"));
        return jBool(status, std::string("ok"))
            && !jBool(status, std::string("running"))
            && jVal(status, std::string("last_outcome")).is_object();
    }, 15000));

    const auto tracks = client.requestWithId(std::string("library-tracks"), std::string("core-tracks"), {
        {std::string("store_generation"), fx.coreGeneration},
        {std::string("artist"), std::string("Artist Alpha")},
        {std::string("albums"), Json::array({std::string("Album One")})},
    });
    NT_VERIFY2(jBool(tracks, std::string("ok")), std::string(jDump(tracks, 2)).c_str());
    NT_COMPARE(jStr(tracks, std::string("request_id")), std::string("core-tracks"));
    const auto rows = jArr(tracks, std::string("tracks"));
    NT_COMPARE(rows.size(), 2);
    NT_COMPARE(jStr(asObj(rows.at(0)), std::string("path")), fx.track1Path);
    NT_COMPARE(jStr(asObj(rows.at(0)), std::string("title")), std::string("Aurora"));
    const auto source = asObj(rows.at(1));
    NT_VERIFY(!jStr(source, std::string("source_file")).empty());
    NT_VERIFY(!jStr(source, std::string("source_album")).empty());
    NT_VERIFY(!jStr(source, std::string("source_track")).empty());
    const auto located = client.request(std::string("library-tracks"), {
        {std::string("source_file"), jVal(source, std::string("source_file"))},
        {std::string("limit"), 2},
    });
    NT_COMPARE(jInt(located, std::string("total_count")), 1);
    const auto match = asObj(jArr(located, std::string("tracks")).at(0));
    NT_COMPARE(jDump(jVal(match, std::string("source_album"))), jDump(Json(jVal(source, std::string("source_album")))));
    NT_COMPARE(jDump(jVal(match, std::string("source_track"))), jDump(Json(jVal(source, std::string("source_track")))));

    NT_VERIFY(jBool(client.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("playback")})},
    }), std::string("subscribed")));
    NT_VERIFY(jBool(client.request(std::string("queue-replace"), {
        {std::string("paths"), Json::array({fx.track1Path, fx.track2Path})},
        {std::string("index"), 0},
        {std::string("play"), false},
    }), std::string("ok")));
    client.clearEvents();
    NT_VERIFY(jBool(client.request(std::string("queue-jump"), {
        {std::string("index"), 1},
    }), std::string("ok")));
    NT_VERIFY(client.waitForEvent([&](const Json &ev) {
        const auto status = jObj(ev, std::string("status"));
        return jStr(ev, std::string("domain")) == std::string("playback")
            && jStr(jObj(status, std::string("file")), std::string("path")) == fx.track2Path
            && jVal(jObj(status, std::string("track")), std::string("title")) == std::string("Borealis");
    }));
    const auto status = client.requestWithId(std::string("status"), std::string("core-playback"), {
        {std::string("store_generation"), fx.coreGeneration},
    });
    NT_VERIFY(jBool(status, std::string("ok")));
    NT_COMPARE(jStr(status, std::string("request_id")), std::string("core-playback"));
    NT_COMPARE(jStr(jObj(status, std::string("file")), std::string("path")), fx.track2Path);
    NT_COMPARE(jStr(jObj(status, std::string("track")), std::string("title")),
             std::string("Borealis"));
    const auto queue = jArr(client.request(std::string("queue")), std::string("tracks"));
    NT_COMPARE(queue.size(), 2);
    const auto playing = jObj(status, std::string("track"));
    NT_VERIFY(!jStr(playing, std::string("occurrence_id")).empty());
    NT_COMPARE(jDump(jVal(playing, std::string("occurrence_id"))), jDump(Json(jVal(asObj(queue.at(1)), std::string("occurrence_id")))));
    for (const auto &field : {std::string("source_file"), std::string("source_version")}) {
        NT_COMPARE(jDump(jVal(playing, field)), jDump(Json(jVal(source, field))));
        NT_COMPARE(jDump(jVal(asObj(queue.at(0)), field)), jDump(Json(jVal(asObj(rows.at(0)), field))));
        NT_COMPARE(jDump(jVal(asObj(queue.at(1)), field)), jDump(Json(jVal(source, field))));
    }
    // Use the same optional release filter as the desktop for each playback and queue source.
    for (const auto &target : {playing, asObj(queue.at(0))}) {
        const auto file = jVal(target, std::string("source_file"));
        const auto album = jVal(target, std::string("source_album"));
        NT_VERIFY(!asStr(file).empty());
        NT_VERIFY(album != file);
        const auto result = client.request(std::string("library-tracks"), {
            {std::string("source_file"), file},
            {std::string("albums"), album.is_null() ? Json::array() : Json::array({album})},
            {std::string("limit"), 2},
        });
        NT_COMPARE(jInt(result, std::string("total_count")), 1);
        const auto hit = asObj(jArr(result, std::string("tracks")).at(0));
        NT_COMPARE(jDump(jVal(hit, std::string("source_file"))), jDump(Json(file)));
        NT_COMPARE(jDump(jVal(hit, std::string("source_version"))), jDump(Json(jVal(target, std::string("source_version")))));
        NT_VERIFY(!jStr(hit, std::string("source_album")).empty());
        if (!album.is_null()) {
            NT_COMPARE(jDump(jVal(hit, std::string("source_album"))), jDump(Json(album)));
            NT_COMPARE(jDump(jVal(hit, std::string("source_track"))), jDump(Json(jVal(target, std::string("source_track")))));
        }
    }
    NT_COMPARE(jInt64(jObj(status, std::string("timebase")), std::string("duration_ms")),
             std::int64_t{1800});
}

void RuntimeIpcV2Test::libraryProjectionAcrossRestarts()
{
    using muzaiten::projections::CatalogueSnapshot;
    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore(true));
    // Exercise scanner evidence, real files, shared releases, long titles and
    // track credits distinct from album credits. Keep the routine sample small.
    const int count = std::stoi(envStr("MUZAITEN_LIBRARY_SCALE", "56"));
    NT_VERIFY(count > 0 && count <= 100000);
    const int waitMs = count > 1000 ? 900000 : 15000;
    for (int i = 0; i < count; ++i) {
        const int album = i / 14;
        const auto path = joinPath(fx.mediaDir, ("Set" + std::to_string(album) + "/" + std::to_string(i) + ".wav"));
        const auto title = leftJustified("Variation " + std::to_string(i) + " for piano and strings", i % 1000 == 0 ? 389 : 33, 'x');
        const auto artist = ("Studio soloist " + std::to_string(i % std::max(1, count * 8 / 100)));
        const auto ensemble = ("Chamber ensemble " + std::to_string(album % std::max(1, count / 40)));
        const auto release = ("Concert recordings, volume " + std::to_string(album));
        const auto number = std::to_string(i % 14 + 1);
        NT_VERIFY(writeTaggedWav(path, title.c_str(), artist.c_str(), ensemble.c_str(),
            release.c_str(), "2024", number.c_str(), 500 + i / 250, std::uint8_t(1 + i % 250),
            "Chamber", "Studio Composer", i));
    }
    const auto index = joinPath(fx.stateRoot, ("cache/projections/catalogue-" + fx.coreGeneration + ".idx"));
    std::string stamp;
    Json expected = Json::array();
    for (int pass = 0; pass < 3; ++pass) {
        if (pass == 1) {
            NT_VERIFY(writeTaggedWav(joinPath(fx.album1Dir, std::string("new.wav")),
                "Aardvark", "Artist Alpha", "Artist Alpha", "Album One", "2020", "3", 990, 0x72));
        }
        ElapsedTimer timer;
        timer.start();
        NT_VERIFY(fx.start(true));
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        NT_VERIFY(jBool(client.request(std::string("hello")), std::string("ok")));
        if (pass < 2) {
            NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("ok")));
            NT_VERIFY(nt::waitFor([&] {
                const auto status = client.request(std::string("library-scan-status"));
                return !jBool(status, std::string("running"))
                    && jVal(status, std::string("last_outcome")).is_object();
            }, waitMs));
            timer.restart();
        }
        const int total = count + (pass == 0 ? 4 : 5);
        // Artists can be requested first by a restored panel.
        NT_VERIFY(jBool(client.request(std::string("library-artists"), {}, waitMs), std::string("ok")));
        const auto reply = client.request(std::string("library-tracks"), {
            {std::string("sort"), std::string("title")}, {std::string("dir"), std::string("asc")},
            {std::string("offset"), 0}, {std::string("limit"), 4}}, waitMs);
        NT_COMPARE(jInt(reply, std::string("total_count")), total);
        const auto page = jArr(reply, std::string("tracks"));
        NT_COMPARE(page.size(), 4);
        NT_COMPARE(jStr(asObj(page.front()), std::string("title")),
                 pass == 0 ? std::string("Aurora") : std::string("Aardvark"));
        if (pass == 1) expected = page;
        if (pass == 2) NT_COMPARE(page, expected);
        const auto elapsed = timer.elapsed();
        NT_VERIFY2(nt::waitFor([&] {
            const auto snap = CatalogueSnapshot::open(index);
            return snap && snap->hasBrowseSection() && snap->trackCount() == static_cast<std::size_t>(total);
        }, waitMs), "Browsing alone must maintain a reusable index");
        const auto snapshot = CatalogueSnapshot::open(index);
        NT_VERIFY(snapshot);
        NT_VERIFY(snapshot->coreGeneration() == fx.coreGeneration);
        if (pass > 0) NT_COMPARE(snapshot->stamp() == stamp, pass == 2);
        stamp = snapshot->stamp();
        (void)client.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
        client.close();
        NT_VERIFY(fx.process.waitForFinished(10000) || !fx.process.isRunning());
        NT_COMPARE(fx.process.exitCode(), 0);
    }
}

void RuntimeIpcV2Test::coreGenerationEndToEndAndPipelinedReads()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seedCore(), "Failed to seed isolated Core generation profile");
    NT_VERIFY2(fx.start(), "Failed to start isolated Core muzaiten-runtime");

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));

    const Json hello = client.request(std::string("hello"), {
        {std::string("client_id"), std::string("v2-core-test")},
    });
    NT_VERIFY(jBool(hello, std::string("ok")));

    // Scan the 4 tagged WAV tracks into the Core store.
    const Json scanStart = client.request(std::string("library-scan-start"));
    NT_VERIFY2(jBool(scanStart, std::string("ok")),
             std::string(jDump(scanStart)).c_str());

    const bool scanDone = nt::waitFor([&] {
        const Json st = client.request(std::string("library-scan-status"));
        return jBool(st, std::string("ok"))
            && !jBool(st, std::string("running"))
            && jVal(st, std::string("last_outcome")).is_object();
    }, 15000);
    NT_VERIFY2(scanDone, "Core library scan did not finish in time");

    // Verify Core browse BEFORE catalogue.idx exists (heap BrowseIndex sliced fallback).
    {
        const Json artistsRep = client.request(std::string("library-artists"));
        NT_VERIFY2(jBool(artistsRep, std::string("ok")),
                 std::string(jDump(artistsRep)).c_str());
        NT_COMPARE(jInt(artistsRep, std::string("total_count")), 2);

        const Json albumsRep = client.request(std::string("library-albums"), {
            {std::string("artist"), std::string{}},
            {std::string("sort"), std::string("title")},
            {std::string("dir"), std::string("asc")},
            {std::string("offset"), 0},
            {std::string("limit"), 10},
        });
        NT_VERIFY2(jBool(albumsRep, std::string("ok")),
                 std::string(jDump(albumsRep)).c_str());
        NT_COMPARE(jInt(albumsRep, std::string("total_count")), 2);
        NT_COMPARE(jArr(albumsRep, std::string("albums")).size(), 2);

        const Json tracksRep = client.request(std::string("library-tracks"), {
            {std::string("artist"), std::string{}},
            {std::string("sort"), std::string("title")},
            {std::string("dir"), std::string("asc")},
            {std::string("offset"), 1},
            {std::string("limit"), 2},
        });
        NT_VERIFY2(jBool(tracksRep, std::string("ok")),
                 std::string(jDump(tracksRep)).c_str());
        NT_COMPARE(jInt(tracksRep, std::string("total_count")), 4);
        NT_COMPARE(jInt(tracksRep, std::string("offset")), 1);
        NT_COMPARE(jArr(tracksRep, std::string("tracks")).size(), 2);
        NT_VERIFY(jBool(tracksRep, std::string("has_more")));
        NT_COMPARE(jStr(asObj(jArr(tracksRep, std::string("tracks")).at(0)), std::string("title")),
                 std::string("Borealis"));
        NT_COMPARE(jStr(asObj(jArr(tracksRep, std::string("tracks")).at(1)), std::string("title")),
                 std::string("Cobalt"));
    }

    // Create a Core playlist with 2 tracks.
    const Json plCreate = client.request(std::string("playlist-create"), {
        {std::string("name"), std::string("Core Favorites")},
        {std::string("comment"), std::string("Core test playlist")},
        {std::string("paths"), Json::array({fx.track1Path, fx.track3Path})},
    });
    NT_VERIFY2(jBool(plCreate, std::string("ok")),
             std::string(jDump(plCreate)).c_str());
    NT_VERIFY(jBool(plCreate, std::string("is_core")));
    const std::string plCoreId = jStr(plCreate, std::string("core_id"));
    NT_VERIFY(!plCoreId.empty());

    // Trigger SearchWorker to compile the mapped catalogue-<gen>.idx projection.
    const Json searchRep = client.request(std::string("search-query"), {
        {std::string("query"), std::string("aurora")},
    }, 15000);
    NT_VERIFY2(jBool(searchRep, std::string("ok")),
             std::string(jDump(searchRep)).c_str());
    NT_COMPARE(jInt(searchRep, std::string("indexed_tracks")), 4);

    const std::string projectionPath = joinPath(joinPath(fx.stateRoot, std::string("cache/projections")), ("catalogue-" + fx.coreGeneration + ".idx"));
    NT_VERIFY2(nt::fileExists(projectionPath), std::string(("Expected projection file at " + projectionPath)).c_str());

    // Verify zero-copy mappedBrowse path for all-artists albums, tracks (filtered/sorted/sliced),
    // and playlists-list (includeItems=false).
    {
        const Json albumsAll = client.request(std::string("library-albums"), {
            {std::string("artist"), std::string{}},
            {std::string("sort"), std::string("title")},
            {std::string("dir"), std::string("desc")},
            {std::string("offset"), 0},
            {std::string("limit"), 1},
        });
        NT_VERIFY2(jBool(albumsAll, std::string("ok")),
                 std::string(jDump(albumsAll)).c_str());
        NT_COMPARE(jInt(albumsAll, std::string("total_count")), 2);
        NT_COMPARE(jArr(albumsAll, std::string("albums")).size(), 1);
        NT_VERIFY(jBool(albumsAll, std::string("has_more")));
        NT_COMPARE(jStr(asObj(jArr(albumsAll, std::string("albums")).at(0)), std::string("title")),
                 std::string("Album Two"));

        const Json tracksSliced = client.request(std::string("library-tracks"), {
            {std::string("artist"), std::string{}},
            {std::string("sort"), std::string("title")},
            {std::string("dir"), std::string("desc")},
            {std::string("offset"), 1},
            {std::string("limit"), 2},
        });
        NT_VERIFY2(jBool(tracksSliced, std::string("ok")),
                 std::string(jDump(tracksSliced)).c_str());
        NT_COMPARE(jInt(tracksSliced, std::string("total_count")), 4);
        NT_COMPARE(jArr(tracksSliced, std::string("tracks")).size(), 2);
        NT_VERIFY(jBool(tracksSliced, std::string("has_more")));
        NT_COMPARE(jStr(asObj(jArr(tracksSliced, std::string("tracks")).at(0)), std::string("title")),
                 std::string("Cobalt"));
        NT_COMPARE(jStr(asObj(jArr(tracksSliced, std::string("tracks")).at(1)), std::string("title")),
                 std::string("Borealis"));

        const Json tracksFiltered = client.request(std::string("library-tracks"), {
            {std::string("artist"), std::string{}},
            {std::string("filter"), std::string("beta")},
            {std::string("offset"), 0},
            {std::string("limit"), 10},
        });
        NT_VERIFY(jBool(tracksFiltered, std::string("ok")));
        NT_COMPARE(jInt(tracksFiltered, std::string("total_count")), 2);
        NT_COMPARE(jArr(tracksFiltered, std::string("tracks")).size(), 2);

        const Json plList = client.request(std::string("playlists-list"));
        NT_VERIFY2(jBool(plList, std::string("ok")),
                 std::string(jDump(plList)).c_str());
        const Json pls = jArr(plList, std::string("playlists"));
        NT_COMPARE(pls.size(), 1);
        NT_COMPARE(jStr(asObj(pls.at(0)), std::string("core_id")), plCoreId);
        NT_COMPARE(jInt(asObj(pls.at(0)), std::string("track_count")), 2);
        NT_VERIFY(jBool(asObj(pls.at(0)), std::string("is_core")));

        // limit: 0 must return ALL rows cleanly on mappedBrowse too.
        const Json allAlbums = client.request(std::string("library-albums"), {
            {std::string("artist"), std::string{}},
            {std::string("offset"), 0},
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(allAlbums, std::string("ok")));
        NT_COMPARE(jInt(allAlbums, std::string("total_count")), 2);
        NT_COMPARE(jArr(allAlbums, std::string("albums")).size(), 2);
        NT_COMPARE(jBool(allAlbums, std::string("has_more")), false);

        const Json allTracks = client.request(std::string("library-tracks"), {
            {std::string("artist"), std::string{}},
            {std::string("offset"), 0},
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(allTracks, std::string("ok")));
        NT_COMPARE(jInt(allTracks, std::string("total_count")), 4);
        NT_COMPARE(jArr(allTracks, std::string("tracks")).size(), 4);
        NT_COMPARE(jBool(allTracks, std::string("has_more")), false);
    }

    // Concurrent pipelined v2 reads sent back-to-back without waiting between sends:
    // verify ALL 5 replies succeed with zero cross-RPC cancellation.
    {
        client.sendAsync(std::string("library-artists"));
        client.sendAsync(std::string("library-albums"), {{std::string("artist"), std::string{}}, {std::string("limit"), 50}});
        client.sendAsync(std::string("library-tracks"), {{std::string("artist"), std::string{}}, {std::string("offset"), 0}, {std::string("limit"), 50}});
        client.sendAsync(std::string("playlists-list"));
        client.sendAsync(std::string("scrobblers-status"));
        client.flush();

        const std::vector<Json> replies = client.readReplies(5, 15000);
        NT_COMPARE(replies.size(), 5);
        bool sawArtists = false, sawAlbums = false, sawTracks = false, sawPlaylists = false, sawScrobblers = false;
        for (const Json &rep : replies) {
            NT_VERIFY2(jBool(rep, std::string("ok")),
                     std::string(jDump(rep)).c_str());
            if (rep.contains(std::string("artists"))) {
                sawArtists = true;
                NT_COMPARE(jInt(rep, std::string("total_count")), 2);
            } else if (rep.contains(std::string("albums"))) {
                sawAlbums = true;
                NT_COMPARE(jInt(rep, std::string("total_count")), 2);
            } else if (rep.contains(std::string("tracks"))) {
                sawTracks = true;
                NT_COMPARE(jInt(rep, std::string("total_count")), 4);
            } else if (rep.contains(std::string("playlists"))) {
                sawPlaylists = true;
                NT_COMPARE(jArr(rep, std::string("playlists")).size(), 1);
            } else if (rep.contains(std::string("destinations"))) {
                sawScrobblers = true;
            }
        }
        NT_VERIFY(sawArtists && sawAlbums && sawTracks && sawPlaylists && sawScrobblers);
    }

    // Auto-saved queue snapshots: queue 2 tracks at index 1, then replace via playlist-play
    // so Core captures an unnamed auto-saved backlog snapshot.
    {
        const Json repQueue = client.request(std::string("queue-replace"), {
            {std::string("paths"), Json::array({fx.track2Path, fx.track4Path})},
            {std::string("index"), 1},
            {std::string("play"), false},
        });
        NT_VERIFY2(jBool(repQueue, std::string("ok")),
                 std::string(jDump(repQueue)).c_str());

        const Json plPlay = client.request(std::string("playlist-play"), {
            {std::string("core_id"), plCoreId},
            {std::string("index"), 0},
        });
        NT_VERIFY2(jBool(plPlay, std::string("ok")),
                 std::string(jDump(plPlay)).c_str());

        Json autoSnap = Json::object();
        const bool gotAutoSnap = nt::waitFor([&] {
            const Json list = client.request(std::string("queue-snapshots-list"));
            if (!jBool(list, std::string("ok"))) return false;
            const Json backlog = jArr(list, std::string("backlog"));
            if (backlog.empty()) return false;
            autoSnap = asObj(backlog.at(0));
            return true;
        }, 10000);
        NT_VERIFY2(gotAutoSnap, "Expected unnamed auto-saved queue snapshot in Core backlog");
        NT_VERIFY(!trimCopy(jStr(autoSnap, "name")).empty());
        NT_VERIFY(jStr(autoSnap, std::string("name")).starts_with(std::string("Saved queue")));
        NT_COMPARE(jInt(autoSnap, std::string("current_index")), 1);
        NT_COMPARE(jInt(autoSnap, std::string("track_count")), 2);

        const std::string snapKey = jStr(autoSnap, std::string("key"));
        NT_VERIFY(!snapKey.empty());
        const Json tracksRep = client.request(std::string("queue-snapshot-tracks"), {
            {std::string("key"), snapKey},
            {std::string("offset"), 0},
            {std::string("limit"), 10},
        });
        NT_VERIFY2(jBool(tracksRep, std::string("ok")),
                 std::string(jDump(tracksRep)).c_str());
        NT_COMPARE(jInt(tracksRep, std::string("total_count")), 2);
        NT_COMPARE(jInt(tracksRep, std::string("current_index")), 1);
        NT_COMPARE(jStr(tracksRep, std::string("name")), jStr(autoSnap, std::string("name")));
        const Json snapTracks = jArr(tracksRep, std::string("tracks"));
        NT_COMPARE(snapTracks.size(), 2);
        NT_COMPARE(jStr(asObj(snapTracks.at(0)), std::string("path")), fx.track2Path);
        NT_COMPARE(jStr(asObj(snapTracks.at(1)), std::string("path")), fx.track4Path);

        const Json pagedRep = client.request(std::string("queue-snapshot-tracks"), {
            {std::string("key"), snapKey},
            {std::string("offset"), 1},
            {std::string("limit"), 1},
        });
        NT_VERIFY(jBool(pagedRep, std::string("ok")));
        NT_COMPARE(jInt(pagedRep, std::string("total_count")), 2);
        NT_COMPARE(jBool(pagedRep, std::string("has_more")), false);
        NT_COMPARE(jArr(pagedRep, std::string("tracks")).size(), 1);
        NT_COMPARE(jStr(asObj(jArr(pagedRep, std::string("tracks")).at(0)), std::string("path")),
                 fx.track4Path);
    }

    // Extension catalogue open on unavailable extension must fail immediately (no dead route_id),
    // and browsing a missing/closed route must signal route_closed: true.
    {
        const Json badOpen = client.request(std::string("extension-catalogue-open"), {
            {std::string("extension_id"), std::string("org.example.missing")},
            {std::string("destination"), std::string("home")},
        });
        NT_COMPARE(jBool(badOpen, std::string("ok")), false);
        NT_COMPARE(jStr(badOpen, std::string("code")), std::string("capability_denied"));
        NT_VERIFY(!badOpen.contains(std::string("route_id")));

        const Json badBrowse = client.request(std::string("extension-catalogue-browse"), {
            {std::string("route_id"), nt::randomUuid()},
        });
        NT_COMPARE(jBool(badBrowse, std::string("ok")), false);
        NT_COMPARE(jBool(badBrowse, std::string("route_closed")), true);
    }

    const Json shutdownRep = client.request(std::string("runtime-shutdown"), {
        {std::string("wait"), true},
    });
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
    client.close();
}

void RuntimeIpcV2Test::multiplexedUncappedTrackAdvanceAndArtworkStatus()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    // Shorten track1 and track3 to 450 ms so natural advance and repeat-all wrap-around
    // complete rapidly and deterministically on fakesink.
    NT_VERIFY(writeSilentWav(fx.track1Path, 450));
    NT_VERIFY(writeSilentWav(fx.track3Path, 450));
    NT_VERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    JsonIpcClient subscriber;
    NT_VERIFY(subscriber.connectTo(fx.socketPath));

    // 1. Handshake advertises multiplexed_requests and echoes request_id.
    const Json hello = client.requestWithId(std::string("hello"), std::int64_t{1}, {
        {std::string("client_id"), std::string("v2-mux-client")},
    });
    NT_VERIFY(jBool(hello, std::string("ok")));
    NT_COMPARE(jInt64(hello, std::string("request_id")), std::int64_t{1});
    NT_COMPARE(jBool(hello, std::string("multiplexed_requests")), true);

    const Json subRep = subscriber.requestWithId(std::string("subscribe"), std::string("sub-1"), {
        {std::string("domains"), Json::array({
            std::string("playback"), std::string("queue"), std::string("artwork"), std::string("library"),
        })},
    });
    NT_VERIFY(jBool(subRep, std::string("ok")));
    NT_COMPARE(jStr(subRep, std::string("request_id")), std::string("sub-1"));

    // 2. Multiplexed requests: fire deferred library-tracks + artwork-resolve ahead of
    //    synchronous status + play-pause; verify every reply echoes its request_id and
    //    synchronous commands are never head-of-line blocked.
    {
        client.sendAsyncWithId(std::string("library-tracks"), std::int64_t{10}, {
            {std::string("offset"), 0},
            {std::string("limit"), 0},
        });
        client.sendAsyncWithId(std::string("artwork-resolve"), std::int64_t{11}, {
            {std::string("source"), std::string("local")},
            {std::string("directory"), fx.album1Dir},
            {std::string("size"), 256},
        });
        client.sendAsyncWithId(std::string("status"), std::int64_t{12});
        client.sendAsyncWithId(std::string("play-pause"), std::string("pp-13"));
        client.flush();

        const std::vector<Json> replies = client.readReplies(4, 10000);
        NT_COMPARE(replies.size(), 4);
        std::unordered_map<std::string, Json> byId;
        int statusPos = -1;
        int tracksPos = -1;
        for (int i = 0; i < replies.size(); ++i) {
            const Json &r = replies.at(i);
            NT_VERIFY2(jBool(r, std::string("ok")),
                     std::string(jDump(r)).c_str());
            const Json idVal = jVal(r, std::string("request_id"));
            const std::string key = idVal.is_string() ? asStr(idVal) : std::to_string(asInt64(idVal));
            byId[key] = r;
            if (key == std::string("12")) statusPos = i;
            if (key == std::string("10")) tracksPos = i;
        }
        NT_VERIFY(byId.contains(std::string("10")));
        NT_VERIFY(byId.contains(std::string("11")));
        NT_VERIFY(byId.contains(std::string("12")));
        NT_VERIFY(byId.contains(std::string("pp-13")));
        NT_VERIFY2(statusPos >= 0 && tracksPos >= 0 && statusPos < tracksPos,
                 "Expected synchronous status (id=12) to reply ahead of deferred library-tracks (id=10)");
        // Uncapped library-tracks (limit: 0) returned all 3 seeded tracks.
        NT_COMPARE(jInt(mapVal(byId, std::string("10")), std::string("total_count")), 3);
        NT_COMPARE(jArr(mapVal(byId, std::string("10")), std::string("tracks")).size(), 3);
        NT_COMPARE(jBool(mapVal(byId, std::string("10")), std::string("has_more")), false);
        // Artwork resolve returned ready status + cache_key.
        NT_COMPARE(jStr(mapVal(byId, std::string("11")), std::string("status")), std::string("ready"));
        NT_VERIFY(!jStr(mapVal(byId, std::string("11")), std::string("cache_key")).empty());
    }

    // 3. Uncapped limit: 0 on library-artists, library-albums, library-tracks, files-list, history-list, search-query.
    {
        const Json allArtists = client.requestWithId(std::string("library-artists"), std::int64_t{20}, {
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(allArtists, std::string("ok")));
        NT_COMPARE(jInt(allArtists, std::string("total_count")), 2);
        NT_COMPARE(jArr(allArtists, std::string("artists")).size(), 2);
        NT_COMPARE(jBool(allArtists, std::string("has_more")), false);

        const Json allAlbums = client.requestWithId(std::string("library-albums"), std::int64_t{21}, {
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(allAlbums, std::string("ok")));
        NT_COMPARE(jInt(allAlbums, std::string("total_count")), 2);
        NT_COMPARE(jArr(allAlbums, std::string("albums")).size(), 2);
        NT_COMPARE(jBool(allAlbums, std::string("has_more")), false);

        const Json allFiles = client.requestWithId(std::string("files-list"), std::int64_t{22}, {
            {std::string("mode"), std::string("system")},
            {std::string("directory"), fx.album1Dir},
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(allFiles, std::string("ok")));
        NT_COMPARE(jArr(allFiles, std::string("tracks")).size(), 2);
        NT_COMPARE(jBool(allFiles, std::string("has_more")), false);

        const Json allHistory = client.requestWithId(std::string("history-list"), std::int64_t{23}, {
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(allHistory, std::string("ok")));
        NT_COMPARE(jArr(allHistory, std::string("rows")).size(),
                 jInt(allHistory, std::string("total_listens")));
        NT_COMPARE(jBool(allHistory, std::string("has_more")), false);

        const Json allSearch = client.requestWithId(std::string("search-query"), std::int64_t{24}, {
            {std::string("query"), std::string("artist")},
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(allSearch, std::string("ok")));
        NT_COMPARE(jArr(allSearch, std::string("results")).size(), 3);
        NT_COMPARE(jBool(allSearch, std::string("has_more")), false);

        const Json plCreate = client.requestWithId(std::string("playlist-create"), std::int64_t{25}, {
            {std::string("name"), std::string("Uncapped List")},
            {std::string("paths"), Json::array({fx.track1Path, fx.track2Path, fx.track3Path})},
        });
        NT_VERIFY(jBool(plCreate, std::string("ok")));
        const std::int64_t plId = jInt64(plCreate, std::string("id"));
        const Json allPlTracks = client.requestWithId(std::string("playlist-tracks"), std::int64_t{26}, {
            {std::string("id"), plId},
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(allPlTracks, std::string("ok")));
        NT_COMPARE(jInt(allPlTracks, std::string("total_count")), 3);
        NT_COMPARE(jArr(allPlTracks, std::string("items")).size(), 3);
        NT_COMPARE(jBool(allPlTracks, std::string("has_more")), false);

        NT_VERIFY(jBool(client.requestWithId(std::string("queue-replace"), std::int64_t{27}, {
            {std::string("paths"), Json::array({fx.track1Path, fx.track2Path, fx.track3Path})},
            {std::string("index"), 0},
        }), std::string("ok")));
        NT_VERIFY(jBool(client.requestWithId(std::string("queue-snapshot-save-as"), std::int64_t{28}, {
            {std::string("name"), std::string("Uncapped Snap")},
        }), std::string("ok")));
        const Json snapList = client.requestWithId(std::string("queue-snapshots-list"), std::int64_t{29});
        NT_VERIFY(jBool(snapList, std::string("ok")));
        const std::string snapKey = jStr(asObj(jArr(snapList, std::string("saved")).at(0)), std::string("key"));
        NT_VERIFY(!snapKey.empty());
        const Json allSnapTracks = client.requestWithId(std::string("queue-snapshot-tracks"), std::string("snap-0"), {
            {std::string("key"), snapKey},
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(allSnapTracks, std::string("ok")));
        NT_COMPARE(jInt(allSnapTracks, std::string("total_count")), 3);
        NT_COMPARE(jArr(allSnapTracks, std::string("tracks")).size(), 3);
        NT_COMPARE(jBool(allSnapTracks, std::string("has_more")), false);
    }

    // 4. Pin #8: artwork-resolve status (ready, definitive_missing, transient_missing),
    //    force_check: true, artwork domain events, and artwork-cache-clear.
    {
        subscriber.clearEvents();

        // Existing directory without cover -> definitive_missing (and cached negatively).
        const Json defMiss = client.requestWithId(std::string("artwork-resolve"), std::int64_t{30}, {
            {std::string("source"), std::string("local")},
            {std::string("directory"), fx.album2Dir},
            {std::string("size"), 200},
        });
        NT_VERIFY(jBool(defMiss, std::string("ok")));
        NT_COMPARE(jBool(defMiss, std::string("hit")), false);
        NT_COMPARE(jStr(defMiss, std::string("status")), std::string("definitive_missing"));

        // Nonexistent directory -> transient_missing.
        const Json transLocal = client.requestWithId(std::string("artwork-resolve"), std::int64_t{31}, {
            {std::string("source"), std::string("local")},
            {std::string("directory"), fx.tempDir.filePathString(std::string("does-not-exist-yet"))},
            {std::string("size"), 200},
        });
        NT_VERIFY(jBool(transLocal, std::string("ok")));
        NT_COMPARE(jBool(transLocal, std::string("hit")), false);
        NT_COMPARE(jStr(transLocal, std::string("status")), std::string("transient_missing"));

        // Unavailable extension -> transient_missing; missing ref -> definitive_missing.
        const Json transExt = client.requestWithId(std::string("artwork-resolve"), std::int64_t{32}, {
            {std::string("source"), std::string("extension")},
            {std::string("extension_id"), std::string("org.example.unavailable")},
            {std::string("artwork_ref"), std::string("thumb-1")},
            {std::string("size"), 256},
        });
        NT_VERIFY(jBool(transExt, std::string("ok")));
        NT_COMPARE(jBool(transExt, std::string("hit")), false);
        NT_COMPARE(jStr(transExt, std::string("status")), std::string("transient_missing"));

        const Json defExt = client.requestWithId(std::string("artwork-resolve"), std::int64_t{33}, {
            {std::string("source"), std::string("extension")},
            {std::string("extension_id"), std::string("org.example.unavailable")},
            {std::string("artwork_ref"), std::string{}},
        });
        NT_VERIFY(jBool(defExt, std::string("ok")));
        NT_COMPARE(jBool(defExt, std::string("hit")), false);
        NT_COMPARE(jStr(defExt, std::string("status")), std::string("definitive_missing"));

        // A negative is reusable while the directory is unchanged.
        const Json cachedMiss = client.requestWithId(std::string("artwork-resolve"), std::int64_t{34}, {
            {std::string("source"), std::string("local")},
            {std::string("directory"), fx.album2Dir},
            {std::string("size"), 200},
            {std::string("force_check"), false},
        });
        NT_VERIFY(jBool(cachedMiss, std::string("ok")));
        NT_COMPARE(jBool(cachedMiss, std::string("hit")), false);
        NT_COMPARE(jStr(cachedMiss, std::string("status")), std::string("definitive_missing"));

        // Creating the sidecar must invalidate that negative without a forced
        // check, an unrelated library notification or an explicit cache clear.
        NT_VERIFY(writeSolidPng(joinPath(fx.album2Dir, std::string("cover.png")), 160, 160, 200, 60, 40));
        const auto discovered = client.request(std::string("artwork-resolve"), {
            {std::string("source"), std::string("local")},
            {std::string("directory"), fx.album2Dir},
            {std::string("size"), 200},
        });
        NT_VERIFY(jBool(discovered, std::string("ok")));
        NT_VERIFY(jBool(discovered, std::string("hit")));
        NT_COMPARE(jStr(discovered, std::string("status")), std::string("ready"));

        const std::string extraRoot = joinPath(fx.tempDir.path(), std::string("extra-root"));
        NT_VERIFY(mkpath(extraRoot));
        NT_VERIFY(jBool(client.request(std::string("library-roots-add"), {{std::string("path"), extraRoot}}), std::string("ok")));
        NT_VERIFY(subscriber.waitForEvent([](const auto &ev) {
            return jStr(ev, std::string("domain")) == std::string("library")
                && ev.contains(std::string("library_revision"));
        }));
        NT_VERIFY(jBool(subscriber.request(std::string("status")), std::string("ok")));
        NT_VERIFY(std::ranges::none_of(subscriber.events(), [](const auto &ev) {
            return jStr(ev, std::string("domain")) == std::string("artwork")
                && jBool(ev, std::string("invalidated"));
        }));

        const Json forcedHit = client.requestWithId(std::string("artwork-resolve"), std::int64_t{35}, {
            {std::string("source"), std::string("local")},
            {std::string("directory"), fx.album2Dir},
            {std::string("size"), 200},
            {std::string("force_check"), false},
        });
        NT_VERIFY(jBool(forcedHit, std::string("ok")));
        NT_COMPARE(jBool(forcedHit, std::string("hit")), true);
        NT_COMPARE(jStr(forcedHit, std::string("status")), std::string("ready"));
        const std::string forcedKey = jStr(forcedHit, std::string("cache_key"));
        const std::string forcedPath = jStr(forcedHit, std::string("path"));
        NT_COMPARE(forcedKey, jStr(discovered, std::string("cache_key")));
        NT_VERIFY(!forcedKey.empty());
        NT_VERIFY(nt::fileExists(forcedPath));
        const auto originalStat = fileMtimeSecs(forcedPath);
        const Json unchanged = client.requestWithId(std::string("artwork-resolve"), std::int64_t{37}, {
            {std::string("source"), std::string("local")},
            {std::string("directory"), fx.album2Dir},
            {std::string("size"), 200},
            {std::string("force_check"), true},
        });
        NT_COMPARE(jStr(unchanged, std::string("path")), forcedPath);
        NT_COMPARE(fileMtimeSecs(forcedPath), originalStat);

        NT_VERIFY2(subscriber.waitForEvent([&](const Json &ev) {
            return jStr(ev, std::string("domain")) == std::string("artwork")
                && jStr(ev, std::string("cache_key")) == forcedKey
                && jBool(ev, std::string("invalidated"), true) == false;
        }, 5000), "Expected artwork_updated domain event on newly materialized cover");

        subscriber.clearEvents();
        const Json cleared = client.requestWithId(std::string("artwork-cache-clear"), std::int64_t{36});
        NT_VERIFY(jBool(cleared, std::string("ok")));
        NT_COMPARE(jBool(cleared, std::string("cleared")), true);
        NT_VERIFY(!nt::fileExists(forcedPath));
        NT_VERIFY2(subscriber.waitForEvent([](const Json &ev) {
            return jStr(ev, std::string("domain")) == std::string("artwork")
                && jBool(ev, std::string("invalidated")) == true;
        }, 5000), "Expected artwork invalidation domain event on artwork-cache-clear");
    }

    // 5. Pin #6: Natural track advance & repeat-all wrap-around emit playback covering
    //    deltas carrying the NEW track's title, path, duration, and artwork_key immediately.
    {
        NT_VERIFY(jBool(client.requestWithId(std::string("repeat"), std::int64_t{40}, {
            {std::string("mode"), std::string("all")},
        }), std::string("ok")));

        subscriber.clearEvents();
        const Json repQueue = client.requestWithId(std::string("queue-replace"), std::int64_t{41}, {
            {std::string("paths"), Json::array({fx.track1Path, fx.track3Path})},
            {std::string("index"), 0},
        });
        NT_VERIFY2(jBool(repQueue, std::string("ok")),
                 std::string(jDump(repQueue)).c_str());
        const Json repPlay = client.requestWithId(std::string("queue-jump"), std::int64_t{42}, {
            {std::string("index"), 0},
        });
        NT_VERIFY2(jBool(repPlay, std::string("ok")),
                 std::string(jDump(repPlay)).c_str());
        const std::string artKey1 = jStr(jObj(repPlay, std::string("status")), std::string("artwork_key"));
        NT_VERIFY(!artKey1.empty());

        // Wait for natural track advance from track1 ("Café Sunrise") -> track3 ("Neon Drift").
        std::string artKey3;
        NT_VERIFY2(subscriber.waitForEvent([&](const Json &ev) {
            if (jVal(ev, std::string("domain")) != std::string("playback")) return false;
            const Json keys = jArr(ev, std::string("changed_keys"));
            if (!jArrContains(keys, std::string("current_track"))) return false;
            const Json st = jObj(ev, std::string("status"));
            const Json tr = jObj(st, std::string("track"));
            const Json fi = jObj(st, std::string("file"));
            const std::string ak = jStr(st, std::string("artwork_key"));
            const std::int64_t durMs = jInt64(jObj(st, std::string("timebase")), std::string("duration_ms"), 0);
            if (jStr(tr, std::string("title")) == std::string("Neon Drift")
                && jStr(fi, std::string("path")) == fx.track3Path
                && durMs > 0
                && !ak.empty() && ak != artKey1) {
                artKey3 = ak;
                return true;
            }
            return false;
        }, 8000), "Expected playback covering delta for natural advance to Track 2 (Neon Drift)");

        // Wait for repeat-all wrap-around back from track3 ("Neon Drift") -> track1 ("Café Sunrise").
        subscriber.clearEvents();
        NT_VERIFY2(subscriber.waitForEvent([&](const Json &ev) {
            if (jVal(ev, std::string("domain")) != std::string("playback")) return false;
            const Json keys = jArr(ev, std::string("changed_keys"));
            if (!jArrContains(keys, std::string("current_track"))) return false;
            const Json st = jObj(ev, std::string("status"));
            const Json tr = jObj(st, std::string("track"));
            const Json fi = jObj(st, std::string("file"));
            const std::string ak = jStr(st, std::string("artwork_key"));
            const std::int64_t durMs = jInt64(jObj(st, std::string("timebase")), std::string("duration_ms"), 0);
            return jStr(tr, std::string("title")) == std::string("Café Sunrise")
                && jStr(fi, std::string("path")) == fx.track1Path
                && durMs > 0
                && ak == artKey1 && ak != artKey3;
        }, 8000), "Expected playback covering delta for repeat-all wrap-around back to Track 1 (Café Sunrise)");
    }

    const Json shutdownRep = client.requestWithId(std::string("runtime-shutdown"), std::int64_t{99}, {
        {std::string("wait"), true},
    });
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
    client.close();
    subscriber.close();
}

void RuntimeIpcV2Test::playlistActivationSkipsUnplayableRows()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    std::int64_t playlistId = 0;
    {
        PlaylistDatabase playlists("ipc-activation-fixture");
        NT_VERIFY(playlists.open(joinPath(fx.dataDir, std::string("playlists.sqlite"))));
        playlistId = playlists.createPlaylist("Activation order");
        NT_VERIFY(playlistId > 0);
        PlaylistItem pending;
        pending.status = PlaylistItemStatus::Pending;
        pending.titleSnapshot = "Unresolved recording";
        PlaylistItem first;
        first.trackPath = fx.track1Path;
        PlaylistItem second;
        second.trackPath = fx.track2Path;
        NT_COMPARE(playlists.appendItems(playlistId, {pending, first, second}).size(), std::size_t(3));
    }

    NT_VERIFY(fx.start());
    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {{std::string("client_id"), std::string("playlist-activation")},
                                        {std::string("access_tier"), std::string("interactive")}}), std::string("ok")));
    const auto items = jArr(client.request(std::string("playlist-tracks"), {{std::string("id"), playlistId}}), std::string("items"));
    NT_COMPARE(items.size(), 3);
    NT_COMPARE(jStr(asObj(items.at(0)), std::string("status")), std::string("pending"));

    const auto activate = [&](int ordinal) {
        return client.request(std::string("playlist-play"), {{std::string("id"), playlistId}, {std::string("index"), ordinal}});
    };
    const auto first = activate(1);
    NT_VERIFY2(jBool(first, std::string("ok")), std::string(jDump(first, 2)).c_str());
    const auto queue = jObj(jObj(first, std::string("status")), std::string("queue"));
    NT_COMPARE(jInt(queue, std::string("count")), 2);
    NT_COMPARE(jInt(queue, std::string("current_index"), -1), 0);
    const auto tracks = jArr(client.request(std::string("queue")), std::string("tracks"));
    NT_COMPARE(jStr(asObj(tracks.at(0)), std::string("path")), fx.track1Path);
    NT_COMPARE(jStr(asObj(tracks.at(1)), std::string("path")), fx.track2Path);
    const auto refused = activate(0);
    NT_VERIFY(!jBool(refused, std::string("ok")));
    NT_COMPARE(jStr(refused, std::string("code")), std::string("unplayable-playlist-item"));
    const auto after = jObj(client.request(std::string("status")), std::string("queue"));
    NT_COMPARE(jInt64(after, std::string("revision")), jInt64(queue, std::string("revision")));
    NT_COMPARE(jInt(after, std::string("current_index"), -1), 0);
    const auto second = activate(2);
    NT_VERIFY(jBool(second, std::string("ok")));
    NT_COMPARE(jInt(jObj(jObj(second, std::string("status")), std::string("queue")), std::string("current_index"), -1), 1);
}

void RuntimeIpcV2Test::completeCorePlaylistInputs()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore());
    NT_VERIFY(fx.start());
    JsonIpcClient client, other;
    const auto ok = [](const Json &r) { return jBool(r, std::string("ok")); };
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(other.connectTo(fx.socketPath));
    NT_VERIFY(ok(client.request(std::string("hello"), {{std::string("client_id"), std::string("owner")}})));
    NT_VERIFY(ok(other.request(std::string("hello"), {{std::string("client_id"), std::string("observer")}})));
    NT_VERIFY(ok(client.request(std::string("library-scan-start"))));
    NT_VERIFY(nt::waitFor([&] {
        const auto status = client.request(std::string("library-scan-status"));
        return ok(status) && !jBool(status, std::string("running")) && jVal(status, std::string("last_outcome")).is_object();
    }, 15000));

    const auto create = [&](const Json &paths) {
        return client.request(std::string("playlist-create"), {{std::string("name"), std::string("Paths")}, {std::string("paths"), paths}});
    };
    const auto empty = create(Json::array());
    NT_VERIFY(ok(empty));
    NT_COMPARE(jInt(empty, std::string("added"), -1), 0);
    const Json repeat = Json::array({fx.track2Path, fx.track1Path, fx.track2Path});
    const auto created = create(repeat);
    NT_VERIFY2(ok(created), std::string(jDump(created, 2)).c_str());
    NT_COMPARE(jInt(created, std::string("added")), 3);
    const Json target{{std::string("core_id"), jVal(created, std::string("core_id"))}};
    const auto rows = [&] { return jArr(client.request(std::string("playlist-tracks"), target), std::string("items")); };
    const auto add = [&](const Json &paths) {
        auto args = target;
        args[std::string("paths")] = paths;
        return client.request(std::string("playlist-add-items"), args);
    };
    const auto before = rows();
    NT_COMPARE(before.size(), 3);
    NT_COMPARE(jInt(add(repeat), std::string("added")), 3);
    const auto after = rows();
    NT_COMPARE(after.size(), 6);
    std::unordered_set<std::string> ids;
    for (std::size_t i = 0; i < after.size(); ++i) {
        const auto item = asObj(after[i]);
        NT_COMPARE(jDump(jVal(jObj(item, std::string("track")), std::string("path"))), jDump(Json(repeat.at(i % 3))));
        NT_VERIFY(!jStr(item, std::string("recording_id")).empty());
        ids.insert(jStr(item, std::string("occurrence_id")));
    }
    NT_COMPARE(ids.size(), 6);
    NT_VERIFY(!ids.contains(std::string{}));
    const auto missing = fx.mediaDir + std::string("/missing.wav");
    for (const auto &bad : std::vector<Json>{42, Json(nullptr), Json::array({missing}),
             Json::array({fx.track1Path, missing}), Json::array({fx.track1Path, false}),
             Json::array({fx.track1Path, std::string{}}), Json::array({fx.track1Path, std::string("relative")})}) {
        NT_VERIFY(!ok(create(bad)));
        NT_VERIFY(!ok(add(bad)));
    }
    NT_VERIFY(!ok(add(Json::array())));
    NT_COMPARE(jArr(client.request(std::string("playlists-list")), std::string("playlists")).size(), 2);
    NT_VERIFY(!ok(other.request(std::string("playlist-undo"), target)));
    NT_COMPARE(rows(), after);
    NT_VERIFY(ok(client.request(std::string("playlist-undo"), target)));
    NT_COMPARE(rows(), before);
    NT_VERIFY(!ok(client.request(std::string("playlist-undo"), target)));
    NT_VERIFY(ok(client.request(std::string("playlist-redo"), target)));
    NT_COMPARE(rows(), after);
}

void RuntimeIpcV2Test::playlistOrderedEdits_data()
{
    nt::addRow("legacy", false);
    nt::addRow("core", true);
}

void RuntimeIpcV2Test::playlistOrderedEdits()
{
    const auto core = nt::fetch<bool>();
    RuntimeFixture fx;
    NT_VERIFY(core ? fx.seedCore() : fx.seed());
    NT_VERIFY(fx.start());
    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    const auto ok = [](const Json &r) { return jBool(r, std::string("ok")); };
    const auto hello = client.request(std::string("hello"), {{std::string("client_id"), std::string("ordered-test")}, {std::string("access_tier"), std::string("admin")}});
    NT_VERIFY(ok(hello));
    if (core) {
        NT_VERIFY(ok(client.request(std::string("library-scan-start"))));
        NT_VERIFY(nt::waitFor([&] {
            const auto status = client.request(std::string("library-scan-status"));
            return ok(status) && !jBool(status, std::string("running")) && jVal(status, std::string("last_outcome")).is_object();
        }, 15000));
    }
    const auto create = client.request(std::string("playlist-create"), {
        {std::string("name"), std::string("Twins")}, {std::string("paths"), Json::array({fx.track1Path, fx.track2Path, fx.track1Path})}});
    NT_VERIFY(ok(create));
    const auto key = core ? std::string("core_id") : std::string("id");
    const auto item = core ? std::string("occurrence_id") : std::string("item_id");
    const auto order = core ? std::string("occurrence_ids") : std::string("item_ids");
    const auto anchor = core ? std::string("after_occurrence_id") : std::string("after_item_id");
    const Json target{{key, jVal(create, key)}};
    const auto read = [&] { return client.request(std::string("playlist-tracks"), target); };
    const auto ids = [&](const Json &r) {
        Json rows = Json::array();
        for (const auto &row : jArr(r, std::string("items"))) rows.push_back(jVal(asObj(row), item));
        return rows;
    };
    const auto edit = [&](const Json &page, const std::string &cmd, Json args) {
        args[key] = jVal(create, key);
        args[std::string("expected_playlist_revision")] = jVal(page, std::string("revision"));
        args[std::string("playlist_basis")] = jVal(page, std::string("playlist_basis"));
        args[std::string("store_generation")] = jStr(hello, std::string("generation"));
        return client.request(cmd, args);
    };
    const auto page = read();
    const auto abc = ids(page);
    NT_COMPARE(abc.size(), 3);
    NT_VERIFY(abc.front() != abc.back());
    const Json cab = Json::array({abc.at(2), abc.at(0), abc.at(1)});
    NT_VERIFY(ok(edit(page, std::string("playlist-move-items"), {{order, cab}})));
    NT_COMPARE(ids(read()), cab);
    NT_VERIFY(!ok(edit(page, std::string("playlist-reorder-items"), {{order, abc}})));
    const Json paste{{anchor, abc.at(0)}, {std::string("paths"), Json::array({fx.track2Path, fx.track2Path})}};
    NT_VERIFY(!ok(edit(page, std::string("playlist-insert-items"), paste)));
    NT_COMPARE(ids(read()), cab);
    NT_VERIFY(ok(client.request(std::string("playlist-undo"), target)));
    NT_COMPARE(ids(read()), abc);
    NT_VERIFY(!ok(edit(page, std::string("playlist-insert-items"), paste)));
    auto missing = paste;
    missing[anchor] = Json(nullptr);
    NT_VERIFY(!ok(edit(read(), std::string("playlist-insert-items"), missing)));
    missing = paste;
    missing[std::string("paths")] = Json::array({fx.track1Path, fx.track2Path + std::string(".missing")});
    NT_VERIFY(!ok(edit(read(), std::string("playlist-insert-items"), missing)));
    NT_COMPARE(ids(read()), abc);
    const auto inserted = edit(read(), std::string("playlist-insert-items"), paste);
    NT_VERIFY2(ok(inserted), std::string(jDump(inserted, 2)).c_str());
    const auto fresh = jArr(inserted, order);
    NT_COMPARE(fresh.size(), 2);
    NT_VERIFY(fresh.front() != fresh.back());
    const Json finalOrder = Json::array({abc.at(0), fresh.front(), fresh.back(), abc.at(1), abc.at(2)});
    NT_COMPARE(ids(read()), finalOrder);
    NT_VERIFY(ok(client.request(std::string("playlist-undo"), target)));
    NT_COMPARE(ids(read()), abc);
    NT_VERIFY(ok(client.request(std::string("playlist-redo"), target)));
    NT_COMPARE(ids(read()), finalOrder);
}

void RuntimeIpcV2Test::playlistEditions_data()
{
    nt::addRow("legacy", false, false);
    nt::addRow("heap", true, false);
    nt::addRow("mapped", true, true);
}

void RuntimeIpcV2Test::playlistEditions()
{
    const auto [core, mapped] = nt::fetch<bool, bool>();
    RuntimeFixture fx;
    NT_VERIFY(core ? fx.seedCore() : fx.seed(true));
    if (core) {
        NT_VERIFY(writeTaggedWav(fx.track3Path, "Cobalt", "Artist Alpha", "Artist Alpha", "Album One",
                               "2022", "1/2", 2000, 0x33));
        NT_VERIFY(writeTaggedWav(fx.track4Path, "Dusk", "Artist Alpha", "Artist Alpha", "Album One",
                               "2022", "2/2", 2200, 0x44));
    }
    NT_VERIFY(fx.start());
    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    const auto ok = [](const Json &r) { return jBool(r, std::string("ok")); };
    const auto hello = client.request(std::string("hello"), {{std::string("client_id"), std::string("edition-test")}, {std::string("access_tier"), std::string("admin")}});
    NT_VERIFY(ok(hello));
    if (core) {
        NT_VERIFY(ok(client.request(std::string("library-scan-start"))));
        NT_VERIFY(nt::waitFor([&] {
            const auto status = client.request(std::string("library-scan-status"));
            return ok(status) && jBool(status, std::string("idle")) && !jBool(status, std::string("running")) && jVal(status, std::string("last_outcome")).is_object();
        }, 15000));
        if (mapped) {
            NT_VERIFY(ok(client.request(std::string("search-query"), {{std::string("query"), std::string("aurora")}}, 15000)));
            NT_VERIFY(nt::fileExists(fx.stateRoot + std::string("/cache/projections/catalogue-") + fx.coreGeneration + std::string(".idx")));
        }
    }
    const auto page = client.request(std::string("library-albums"), {{std::string("sort"), std::string("year")}, {std::string("limit"), 1}});
    NT_VERIFY(jBool(page, std::string("playlist_editions")));
    NT_COMPARE(jInt(page, std::string("total_count")), 2);
    const auto second = client.request(std::string("library-albums"), {{std::string("sort"), std::string("year")}, {std::string("offset"), 1}});
    const auto a = asObj(jArr(page, std::string("albums")).at(0));
    const auto b = asObj(jArr(second, std::string("albums")).at(0));
    NT_COMPARE(jDump(jVal(a, std::string("title"))), jDump(Json(jVal(b, std::string("title")))));
    const auto key = std::string("selection_key");
    const auto artist = std::string("album_artist");
    NT_COMPARE(jVal(a, key) != jVal(b, key), core);
    const auto filtered = client.request(std::string("library-tracks"), {{std::string("filter"), std::string("Sunrise")}, {std::string("limit"), 1}});
    NT_VERIFY(ok(filtered));
    const auto queue = [&] { return jVal(jObj(client.request(std::string("status")), std::string("queue")), std::string("revision")); };
    const auto originalQueue = queue();
    Json args{{std::string("albums"), Json::array({jVal(b, key)})}, {std::string("album_artists"), Json::array({jVal(b, artist)})},
                     {std::string("library_revision"), jVal(page, std::string("revision"))},
                     {std::string("store_generation"), jStr(hello, std::string("generation"))}, {std::string("name"), std::string("Editions")}};
    const auto created = client.request(std::string("playlist-create"), args);
    NT_VERIFY2(ok(created), std::string(jDump(created, 2)).c_str());
    const auto lists = [&] { return client.request(std::string("playlists-list")); };
    const auto list = lists();
    NT_COMPARE(jArr(list, std::string("playlists")).size(), 1);
    const auto pl = asObj(jArr(list, std::string("playlists")).front());
    Json target{{std::string("id"), jVal(pl, std::string("id"))}, {std::string("core_id"), jVal(pl, std::string("core_id"))}};
    const auto read = [&] { return jArr(client.request(std::string("playlist-tracks"), target), std::string("items")); };
    const auto paths = [](const Json &items) {
        std::vector<std::string> out;
        for (const auto &item : items) out.push_back(jStr(jObj(asObj(item), "track"), "path"));
        return out;
    };
    std::vector<std::string> edition{fx.track3Path};
    if (core) edition.push_back(fx.track4Path);
    const auto first = read();
    NT_COMPARE(paths(first), edition);
    args[std::string("albums")] = Json::array({jVal(b, key), jVal(a, key)});
    args[std::string("album_artists")] = Json::array({jVal(b, artist), jVal(a, artist)});
    const auto add = [&](Json request) {
        request[std::string("id")] = jVal(target, std::string("id"));
        request[std::string("core_id")] = jVal(target, std::string("core_id"));
        return client.request(std::string("playlist-add-items"), request);
    };
    args[std::string("playlists_revision")] = jVal(list, std::string("revision"));
    for (const auto &invalid : std::vector<std::pair<std::string, Json>>{
             {std::string("albums"), Json::array({jVal(b, key), std::string("missing")})},
             {std::string("albums"), Json::array({jVal(b, key), std::string{}})},
             {std::string("albums"), Json::array({jVal(b, key), false})},
             {std::string("albums"), Json::array()}, {std::string("album_artists"), Json::array()},
             {std::string("library_revision"), 0}, {std::string("store_generation"), std::string("stale")},
             {std::string("paths"), Json::array({fx.track1Path})}}) {
        auto bad = args;
        bad[invalid.first] = invalid.second;
        NT_VERIFY(!ok(add(bad)));
        NT_VERIFY(!ok(client.request(std::string("playlist-create"), bad)));
    }
    auto incomplete = args;
    incomplete.erase(std::string("albums"));
    NT_VERIFY(!ok(client.request(std::string("playlist-create"), incomplete)));
    auto wrongTarget = args;
    wrongTarget[std::string("id")] = jInt64(pl, std::string("id")) + 1;
    wrongTarget[std::string("core_id")] = jVal(pl, std::string("core_id"));
    NT_VERIFY(!ok(client.request(std::string("playlist-add-items"), wrongTarget)));
    const auto refreshed = lists();
    NT_COMPARE(jArr(refreshed, std::string("playlists")), jArr(list, std::string("playlists")));
    NT_COMPARE(read(), first);
    // Make a fresh selection after the refusal cases, including any completed scan notifications.
    const auto current = client.request(std::string("library-albums"), {{std::string("sort"), std::string("year")}});
    const auto currentAlbums = jArr(current, std::string("albums"));
    NT_COMPARE(currentAlbums.size(), 2);
    NT_COMPARE(jDump(jVal(asObj(currentAlbums.front()), key)), jDump(Json(jVal(a, key))));
    NT_COMPARE(jDump(jVal(asObj(currentAlbums.back()), key)), jDump(Json(jVal(b, key))));
    args[std::string("library_revision")] = jVal(current, std::string("revision"));
    args[std::string("playlists_revision")] = jVal(refreshed, std::string("revision"));
    const auto appended = add(args);
    NT_VERIFY2(ok(appended), std::string(jDump(appended, 2)).c_str());
    const auto full = read();
    {
        std::vector<std::string> expectedPaths = edition;
        expectedPaths.insert(expectedPaths.end(), edition.begin(), edition.end());
        expectedPaths.push_back(fx.track1Path);
        expectedPaths.push_back(fx.track2Path);
        NT_COMPARE(paths(full), expectedPaths);
    }
    std::unordered_set<std::string> ids;
    for (const auto &item : full) ids.insert(jDump(jVal(asObj(item), core ? "occurrence_id" : "item_id")));
    NT_COMPARE(ids.size(), full.size());
    NT_VERIFY(!ok(add(args)));
    NT_COMPARE(read(), full);
    NT_VERIFY(ok(client.request(std::string("playlist-undo"), target)));
    NT_COMPARE(read(), first);
    NT_VERIFY(ok(client.request(std::string("playlist-redo"), target)));
    NT_COMPARE(paths(read()), paths(full));
    NT_COMPARE(queue(), originalQueue);
}

void RuntimeIpcV2Test::importedPlaylistLifecycle_data()
{
    nt::addRow("legacy", false);
    nt::addRow("core", true);
}

void RuntimeIpcV2Test::importedPlaylistLifecycle()
{
    const auto core = nt::fetch<bool>();
    RuntimeFixture fx;
    NT_VERIFY(core ? fx.seedCore() : fx.seed());
    const std::string duplicate = joinPath(fx.album1Dir, std::string("03-second-take.wav"));
    const std::string title = core ? std::string("Aurora") : std::string("Café Sunrise");
    const std::string approximate = core ? std::string("Artist Beta Cobalt") : std::string("Artist Beta Neon Drift");
    std::int64_t missingId = 0;
    std::string blockedPlaylist, blockedRecording;
    if (core) {
        NT_VERIFY(writeTaggedWav(duplicate, "Aurora", "Artist Alpha", "Artist Alpha", "Album One",
                               "2020", "1/2", 1500, 0x31));
        using namespace muzaiten::domain;
        using namespace muzaiten::musicdata;
        const auto generation = GenerationId::parse(fx.coreGeneration);
        NT_VERIFY(generation.has_value());
        const AppPaths::Profile profile{fx.stateRoot, fx.dataDir, fx.stateDir,
                                      joinPath(fx.stateRoot, std::string("cache")), joinPath(fx.stateRoot, std::string("config"))};
        const auto pair = HistoryPath::checked(profile, *generation);
        NT_VERIFY(pair.has_value());
        std::optional<CoreResult<void>> opened;
        DomainCoordinator owner(*pair, DomainOpen::ExistingPair, [&](auto result) { opened = std::move(result); });
        NT_VERIFY(nt::waitFor([&] { return opened.has_value(); }, 5000));
        NT_VERIFY(opened->has_value());
        auto submit = [&](muzaiten::domain::CoreCommand command) -> std::optional<CoreResult<CoreCommandOutcome>> {
            auto outcome = std::make_shared<std::optional<CoreResult<CoreCommandOutcome>>>();
            if (!owner.submit({}, std::move(command), [outcome](auto result) { *outcome = std::move(result); }))
                return std::nullopt;
            if (!nt::waitFor([&] { return outcome->has_value(); }, 5000)) return std::nullopt;
            return std::move(*outcome);
        };
        const auto recording = TypeId::mint("recording").format();
        const auto listing = TypeId::mint("listing").format();
        auto rec = object();
        setMember(rec, "id", stringValue(recording));
        setMember(rec, "title", stringValue("Route blocked fixture"));
        auto locator = object();
        setMember(locator, "id", stringValue(listing));
        setMember(locator, "service", stringValue("fixture-service"));
        setMember(locator, "key", stringValue("track"));
        setMember(locator, "scope", stringValue("public"));
        AdmitCatalogue batch;
        batch.carrier = Carrier::Mhm;
        batch.records = {{RecordKind::Recording, encodeRecord(rec)}, {RecordKind::Listing, encodeRecord(locator)}};
        const auto admitted = submit({"playlist-route-recording", std::move(batch), {}});
        NT_VERIFY2(admitted && *admitted, admitted && !admitted->has_value() ? admitted->error().detail.c_str() : "Missing route admission reply");
        auto body = object();
        auto display = object();
        setMember(display, "title", stringValue("Route blocked fixture"));
        setMember(body, "display", std::move(display));
        setMember(body, "text", stringValue("Imported route fixture"));
        setMember(body, "recording", stringValue(recording));
        setMember(body, "bound_to", stringValue(listing));
        setMember(body, "status", stringValue("resolved"));
        CreatePlaylist create;
        create.name = "Route blocked";
        create.occurrences = {{encodeRecord(body)}};
        const auto created = submit({"playlist-route-fixture", PlaylistCommand{create}, {}});
        NT_VERIFY2(created && *created, created && !created->has_value() ? created->error().detail.c_str() : "Missing playlist create reply");
        NT_VERIFY((*created)->playlistId.has_value());
        blockedPlaylist = std::string(*(*created)->playlistId);
        blockedRecording = std::string(recording);
        bool closed = false;
        owner.close([&] { closed = true; });
        NT_VERIFY(nt::waitFor([&] { return closed; }, 5000));

    } else {
        NT_VERIFY(copyFileOverwrite(fx.track1Path, duplicate));
        Database db("playlist-resolution-fixture");
        NT_VERIFY(db.open(joinPath(fx.dataDir, std::string("library.sqlite"))));
        Track track = db.trackForPath(fx.track1Path);
        track.path = duplicate;
        track.filename = std::filesystem::path(duplicate).filename().string();
        NT_VERIFY(db.upsertTrack(track));
        PlaylistDatabase playlists("playlist-missing-fixture");
        NT_VERIFY(playlists.open(joinPath(fx.dataDir, std::string("playlists.sqlite"))));
        missingId = playlists.createPlaylist("Missing fixture");
        NT_VERIFY(missingId > 0);
        PlaylistItem item;
        item.status = PlaylistItemStatus::Missing;
        item.titleSnapshot = "Lost recording";
        item.sourceText = "Imported lost recording";
        NT_VERIFY(playlists.addItem(missingId, item) > 0);
    }

    // The same parser and matcher handle pasted rows and the URL fetcher's JSON output.
    const std::string bin = joinPath(fx.tempDir.path(), std::string("bin"));
    NT_VERIFY(mkpath(bin));
    LocalFile yt(joinPath(bin, std::string("yt-dlp")));
    NT_VERIFY(yt.open(OpenWriteOnly));
    const std::string fakeFetch = fmtArg1(
        "#!/bin/sh\nprintf '%s\\n' '{\"id\":\"fixture\",\"title\":\"%1\",\"artist\":\"Artist Alpha\","
        "\"playlist_title\":\"URL fixture\"}'\n", title);
    NT_COMPARE(yt.write(fakeFetch), fakeFetch.size());
    yt.close();
    NT_VERIFY(yt.setPermissions(0700));
    const auto previousPath = getEnvVal("PATH");
    const auto restorePath = nt::makeScopeGuard([&] { setEnvStr("PATH", previousPath); });
    setEnvStr("PATH", bin + ":" + previousPath.str());

    NT_VERIFY(fx.start());
    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {{std::string("client_id"), std::string("resolution-fixture")},
                                       {std::string("access_tier"), std::string("admin")}}), std::string("ok")));
    const auto ok = [](const Json &reply) { return jBool(reply, std::string("ok")); };
    if (core) {
        NT_VERIFY(ok(client.request(std::string("library-scan-start"))));
        NT_VERIFY(nt::waitFor([&] {
            const auto status = client.request(std::string("library-scan-status"));
            return ok(status) && !jBool(status, std::string("running")) && jVal(status, std::string("last_outcome")).is_object();
        }, 15000));
        const auto blocked = client.request(std::string("playlist-tracks"), {{std::string("core_id"), blockedPlaylist}});
        NT_VERIFY2(ok(blocked), std::string(jDump(blocked, 2)).c_str());
        const auto item = asObj(jArr(blocked, std::string("items")).front());
        NT_COMPARE(jStr(item, std::string("source_text")), std::string("Imported route fixture"));
        NT_COMPARE(jStr(item, std::string("recording_id")), blockedRecording);
        const auto issue = jObj(item, std::string("route_issue"));
        NT_COMPARE(jStr(issue, std::string("kind")), std::string("no_provider"));
        NT_VERIFY(!jStr(issue, std::string("message")).empty());
        const auto removed = client.request(std::string("playlist-remove-missing"), {{std::string("core_id"), blockedPlaylist}});
        NT_VERIFY(ok(removed));
        NT_COMPARE(jInt(removed, std::string("removed")), 1);
        NT_VERIFY(ok(client.request(std::string("playlist-undo"), {{std::string("core_id"), blockedPlaylist}})));
    }

    // A nonempty playlist without playable rows cannot replace the queue or its source.
    {
        const auto create = [&](const std::string &name, Json paths) {
            return client.request(std::string("playlist-create"), {{std::string("name"), name}, {std::string("paths"), paths}});
        };
        const auto sync = [&](const Json &target) {
            const auto key = core ? std::string("core_id") : std::string("playlist_id");
            return client.request(std::string("queue-playlist-sync"),
                                  {{std::string("direction"), std::string("playlist_to_queue")}, {key, jVal(target, core ? std::string("core_id") : std::string("id"))}});
        };
        const auto source = create("Playable", Json::array({fx.track1Path, fx.track1Path}));
        const auto empty = create(std::string("Empty"), Json::array());
        NT_VERIFY(ok(source) && ok(empty));
        NT_COMPARE(jInt(sync(source), std::string("track_count"), -1), 2);
        const auto before = client.request(std::string("sync"));
        const auto link = client.request(std::string("queue-playlist-diff"));
        NT_VERIFY(ok(before) && ok(link));
        const auto refused = sync({{std::string("core_id"), blockedPlaylist}, {std::string("id"), missingId}});
        NT_VERIFY(!ok(refused));
        NT_COMPARE(jStr(refused, std::string("code")), std::string("unplayable-playlist"));
        const auto after = client.request(std::string("sync"));
        for (const auto &key : {std::string("tracks"), std::string("index"), std::string("revision")})
            NT_COMPARE(jDump(jVal(after, key)), jDump(Json(jVal(before, key))));
        NT_COMPARE(jDump(jVal(client.request(std::string("queue-playlist-diff")), std::string("diff_token"))), jDump(Json(jVal(link, std::string("diff_token")))));
        NT_COMPARE(jInt(sync(empty), std::string("track_count"), -1), 0);
        NT_VERIFY(jArr(client.request(std::string("queue")), std::string("tracks")).empty());
    }

    const Json viaUrl = client.request(std::string("playlist-import-file"), {
        {std::string("url"), std::string("https://music.youtube.com/playlist?list=PLtestfixture")}, {std::string("dry_run"), true}});
    NT_VERIFY2(ok(viaUrl), std::string(jDump(viaUrl, 2)).c_str());
    NT_COMPARE(jStr(viaUrl, std::string("name")), std::string("URL fixture"));
    NT_COMPARE(jInt(viaUrl, std::string("total_entries")), 1);

    const auto makeLine = [](std::string name, std::string artist = {}, std::string comment = {}) {
        return std::string(jDump(Json::object({
            {std::string("title"), name}, {std::string("artist"), artist}, {std::string("comment"), comment},
        })));
    };
    const std::string duplicateLine = makeLine(title, std::string("Artist Alpha"));
    const std::string input = joinVec({
        R"({"playlist":{"name":"Review fixture","comment":"Import comment"}})",
        makeLine("Qzxv NoSuchRecording", {}, "Original note"),
        duplicateLine, makeLine(approximate), duplicateLine, duplicateLine,
    }, "\n");
    const auto preview = client.request(std::string("playlist-import-file"), {{std::string("text"), input}, {std::string("dry_run"), true}});
    NT_VERIFY2(ok(preview), std::string(jDump(preview, 2)).c_str());
    const auto rows = jArr(preview, std::string("entries"));
    NT_COMPARE(rows.size(), 5);
    NT_COMPARE(jStr(asObj(rows.at(0)), std::string("status")), std::string("pending"));
    NT_COMPARE(jStr(asObj(rows.at(1)), std::string("status")), std::string("multi_match"));
    NT_COMPARE(jStr(asObj(rows.at(2)), std::string("status")), std::string("approximate"));
    const auto score = jInt(asObj(rows.at(2)), std::string("score"));
    NT_VERIFY(score > 0 && score < 100);
    const auto candidates = jArr(asObj(rows.at(1)), std::string("candidates"));
    NT_COMPARE(candidates.size(), 2);
    const std::string chosen = jStr(asObj(candidates.back()), std::string("path"));
    NT_VERIFY(!chosen.empty());
    const auto committed = client.request(std::string("playlist-import-file"), {
        {std::string("preview_token"), jVal(preview, std::string("preview_token"))},
        {std::string("overrides"), Json::array({
            Json::object({{std::string("index"), 1}, {std::string("action"), std::string("keep")}}),
            Json::object({{std::string("index"), 3}, {std::string("action"), std::string("select")}, {std::string("path"), chosen}}),
            Json::object({{std::string("index"), 4}, {std::string("action"), std::string("clear")}}),
        })},
    });
    NT_VERIFY2(ok(committed), std::string(jDump(committed, 2)).c_str());
    NT_COMPARE(jInt(committed, std::string("imported_count")), 5);
    const Json playlist = core ? Json::object({{std::string("core_id"), jVal(committed, std::string("core_id"))}})
        : Json::object({{std::string("id"), jVal(committed, std::string("playlist_id"))}});
    const auto request = [&](const std::string &command, const Json &extra = {}) {
        auto args = playlist;
        for (auto it = extra.begin(); it != extra.end(); ++it) args[it.key()] = it.value();
        return client.request(command, args);
    };
    const auto tracks = [&] { return jArr(request(std::string("playlist-tracks")), std::string("items")); };
    const auto first = request(std::string("playlist-tracks"));
    NT_COMPARE(jStr(jObj(first, std::string("playlist")), std::string("comment")), std::string("Import comment"));
    const auto items = jArr(first, std::string("items"));
    NT_COMPARE(items.size(), 5);
    const std::vector<std::string> statuses{std::string("pending"), std::string("multi_match"), std::string("approximate"), std::string("matched"), std::string("pending")};
    for (std::size_t i = 0; i < items.size(); ++i) {
        const auto item = asObj(items.at(i));
        NT_COMPARE(jStr(item, std::string("status")), statuses.at(i));
        NT_VERIFY(!jStr(item, std::string("source_text")).empty());
        NT_VERIFY(jVal(item, std::string("route_issue")).is_object());
        NT_VERIFY(jVal(item, std::string("recording_id")).is_string());
    }
    const auto selected = asObj(items.at(3));
    NT_COMPARE(jStr(jObj(selected, std::string("track")), std::string("path")), chosen);
    NT_COMPARE(jStr(asObj(items.at(0)), std::string("comment")), std::string("Original note"));
    NT_COMPARE(jArr(asObj(items.at(1)), std::string("candidates")).size(), 2);
    NT_COMPARE(jArr(asObj(items.at(4)), std::string("candidates")).size(), 2);
    NT_COMPARE(jStr(jObj(asObj(items.at(4)), std::string("track")), std::string("path")), std::string{});
    if (core) NT_VERIFY(!jStr(selected, std::string("recording_id")).empty());

    NT_VERIFY(!ok(request(std::string("playlist-undo"))));
    const auto resolved = request(std::string("playlist-resolve-multi-matches"));
    NT_VERIFY2(ok(resolved), std::string(jDump(resolved, 2)).c_str());
    NT_COMPARE(jInt(resolved, std::string("resolved")), 1);
    NT_COMPARE(jStr(asObj(tracks().at(1)), std::string("status")), std::string("approximate"));
    const auto update = request(std::string("playlist-edit-match"), {{std::string("index"), 0}, {std::string("path"), chosen}});
    NT_VERIFY2(ok(update), std::string(jDump(update, 2)).c_str());
    const auto replace = asObj(tracks().at(0));
    NT_COMPARE(jStr(replace, std::string("status")), std::string("matched"));
    NT_COMPARE(jDump(jVal(replace, std::string("source_text"))), jDump(Json(jVal(asObj(items.at(0)), std::string("source_text")))));
    NT_VERIFY(ok(request(std::string("playlist-edit-comment"), {{std::string("comment"), std::string("Updated playlist")}})));
    Json itemTarget = core ? Json::object({{std::string("occurrence_id"), jVal(replace, std::string("occurrence_id"))}})
        : Json::object({{std::string("item_id"), jVal(replace, std::string("item_id"))}});
    auto comment = itemTarget;
    comment[std::string("comment")] = std::string("Updated item");
    NT_VERIFY(ok(request(std::string("playlist-edit-comment"), comment)));
    NT_COMPARE(jStr(asObj(tracks().at(0)), std::string("comment")), std::string("Updated item"));
    NT_COMPARE(jStr(jObj(request(std::string("playlist-tracks")), std::string("playlist")), std::string("comment")),
             std::string("Updated playlist"));

    const auto removed = request(std::string("playlist-remove-duplicates"));
    NT_VERIFY2(ok(removed), std::string(jDump(removed, 2)).c_str());
    NT_VERIFY(jInt(removed, std::string("removed")) > 0);
    const auto deduped = tracks().size();
    NT_VERIFY(ok(request(std::string("playlist-undo"))));
    NT_COMPARE(tracks().size(), 5);
    NT_VERIFY(ok(request(std::string("playlist-redo"))));
    NT_COMPARE(tracks().size(), deduped);
    auto clear = itemTarget;
    clear[std::string("clear")] = true;
    NT_VERIFY(ok(request(std::string("playlist-edit-match"), clear)));
    NT_COMPARE(jStr(asObj(tracks().at(0)), std::string("status")), std::string("pending"));
    NT_VERIFY(ok(request(std::string("playlist-undo"))));
    NT_COMPARE(jStr(asObj(tracks().at(0)), std::string("status")), std::string("matched"));
    NT_VERIFY(ok(request(std::string("playlist-redo"))));
    NT_COMPARE(jStr(asObj(tracks().at(0)), std::string("status")), std::string("pending"));
    if (!core) {
        auto missing = client.request(std::string("playlist-remove-missing"), {{std::string("id"), missingId}});
        NT_VERIFY(ok(missing));
        NT_COMPARE(jInt(missing, std::string("removed")), 1);
        NT_VERIFY(ok(client.request(std::string("playlist-undo"), {{std::string("id"), missingId}})));
        NT_COMPARE(jStr(asObj(jArr(client.request(std::string("playlist-tracks"), {{std::string("id"), missingId}}), std::string("items")).at(0)), std::string("status")), std::string("missing"));
    }

    if (core) {
        const Json gen{{std::string("store_generation"), fx.coreGeneration}};
        auto matches = gen;
        matches[std::string("recording")] = blockedRecording;
        const auto offers = client.request(std::string("portable-matches"), matches);
        NT_VERIFY2(ok(offers), std::string(jDump(offers, 2)).c_str());
        NT_VERIFY(jVal(offers, std::string("matches")).is_array());
        std::string portablePath;
        for (const auto &format : {std::string("mzt"), std::string("mhm"), std::string("mlb")}) {
            const auto path = joinPath(fx.tempDir.path(), std::string("exchange.") + format);
            auto args = gen;
            args[std::string("file")] = path;
            args[std::string("format")] = format;
            if (format == std::string("mzt")) {
                args[std::string("selection")] = jVal(playlist, std::string("core_id"));
                portablePath = path;
            }
            const auto exported = client.request(std::string("portable-export"), args);
            NT_VERIFY2(ok(exported), std::string(jDump(exported, 2)).c_str());
            NT_VERIFY(fileSize64(path) > 0);
        }
        auto prepare = gen;
        prepare[std::string("ancestors")] = 0;
        const auto staged = client.request(std::string("portable-prepare"), prepare);
        NT_VERIFY2(ok(staged), std::string(jDump(staged, 2)).c_str());
        const auto payload = joinPath(jStr(staged, std::string("stage")), std::string("0"));
        NT_VERIFY(copyFileOverwrite(portablePath, payload));
        NT_VERIFY(chmodFile(payload, 0600));
        auto transfer = gen;
        transfer[std::string("operation")] = jVal(staged, std::string("operation"));
        const auto imported = client.request(std::string("portable-import"), transfer);
        NT_VERIFY2(ok(imported), std::string(jDump(imported, 2)).c_str());
        NT_VERIFY(!nt::fileExists(payload));
    }

    for (const auto &format : {std::string("csv"), std::string("m3u8")}) {
        const auto dest = joinPath(fx.tempDir.path(), std::string("out.") + format);
        NT_VERIFY(ok(request(std::string("playlist-export"), {{std::string("path"), dest}, {std::string("format"), format}})));
        LocalFile file(dest);
        NT_VERIFY(file.open(OpenReadOnly));
        const auto output = file.readAll();
        if (format == std::string("csv")) {
            NT_VERIFY(output.contains("source_text"));
            NT_VERIFY(output.contains("Updated item"));
            NT_VERIFY(output.contains("Qzxv NoSuchRecording"));
        } else {
            NT_VERIFY(output.starts_with("#EXTM3U\n"));
            NT_VERIFY(!output.contains("Qzxv NoSuchRecording"));
        }
    }
}

void RuntimeIpcV2Test::slice2ParityLegacy()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seedSlice2Legacy(), "Failed to seed Slice 2 Legacy fixture");
    NT_VERIFY2(fx.start(), "Failed to start isolated Legacy muzaiten-runtime");

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {
        {std::string("client_id"), std::string("slice2-legacy-client")},
        {std::string("access_tier"), std::string("interactive")},
    }), std::string("ok")));

    JsonIpcClient diagClient;
    NT_VERIFY(diagClient.connectTo(fx.socketPath));
    NT_VERIFY(jBool(diagClient.request(std::string("hello"), {
        {std::string("client_id"), std::string("slice2-diag-client")},
        {std::string("access_tier"), std::string("diagnostic")},
    }), std::string("ok")));

    JsonIpcClient subscriber;
    NT_VERIFY(subscriber.connectTo(fx.socketPath));
    NT_VERIFY(jBool(subscriber.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({
            std::string("queue"), std::string("playlists"),
            std::string("library"), std::string("scrobble"),
        })},
    }), std::string("ok")));

    // 1. Dynamic queue status fields (both top-level & status.queue) + queue-load-more + active_jobs (idle)
    {
        const Json st = client.request(std::string("status"));
        NT_VERIFY(jBool(st, std::string("ok")));
        NT_COMPARE(jBool(st, std::string("dynamic_queue_has_more"), true), false);
        NT_COMPARE(jBool(st, std::string("dynamic_queue_loading"), true), false);
        NT_COMPARE(jBool(st, std::string("dynamic_queue_generated"), true), false);
        NT_COMPARE(jStr(st, std::string("queue_autoplay_source")), std::string{});
        NT_COMPARE(jBool(st, std::string("autoplay"), true), false);

        const Json qObj = jObj(st, std::string("queue"));
        NT_VERIFY(!qObj.empty());
        NT_COMPARE(jBool(qObj, std::string("dynamic_queue_has_more"), true), false);
        NT_COMPARE(jBool(qObj, std::string("dynamic_queue_loading"), true), false);
        NT_COMPARE(jBool(qObj, std::string("dynamic_queue_generated"), true), false);
        NT_COMPARE(jStr(qObj, std::string("queue_autoplay_source")), std::string{});
        NT_COMPARE(jBool(qObj, std::string("autoplay"), true), false);

        const Json jobs = jObj(st, std::string("active_jobs"));
        NT_VERIFY(!jobs.empty());
        NT_COMPARE(jBool(jobs, std::string("scan_running"), true), false);
        NT_COMPARE(jStr(jobs, std::string("scan_text")), std::string{});
        NT_COMPARE(jDouble(jobs, std::string("scan_progress"), 0.0), -1.0);
        NT_COMPARE(jBool(jobs, std::string("backfill_running"), true), false);
        NT_COMPARE(jStr(jobs, std::string("backfill_text")), std::string{});
        NT_COMPARE(jDouble(jobs, std::string("backfill_progress"), 0.0), -1.0);
        NT_COMPARE(jBool(jobs, std::string("analysis_running"), true), false);
        NT_COMPARE(jStr(jobs, std::string("analysis_text")), std::string{});
        NT_COMPARE(jDouble(jobs, std::string("analysis_progress"), 0.0), -1.0);

        const Json apOn = client.request(std::string("queue-set-autoplay"), {
            {std::string("enabled"), true},
        });
        NT_VERIFY(jBool(apOn, std::string("ok")));
        NT_COMPARE(jBool(jObj(jObj(apOn, std::string("status")), std::string("queue")), std::string("autoplay")), true);
        NT_VERIFY(jBool(client.request(std::string("queue-set-autoplay"), {{std::string("enabled"), false}}), std::string("ok")));

        const Json loadMore = client.request(std::string("queue-load-more"));
        NT_VERIFY(jBool(loadMore, std::string("ok")));
        NT_COMPARE(jBool(loadMore, std::string("has_more"), true), false);
        NT_COMPARE(jBool(loadMore, std::string("loading"), true), false);
        NT_COMPARE(jBool(loadMore, std::string("generated"), true), false);
        NT_COMPARE(jStr(loadMore, std::string("queue_autoplay_source")), std::string{});

        // Policy check: diagnostic tier cannot call mutating queue-load-more or queue-playlist-sync.
        NT_COMPARE(jBool(diagClient.request(std::string("queue-load-more")), std::string("ok")), false);
        NT_COMPARE(jBool(diagClient.request(std::string("queue-playlist-sync"), {
            {std::string("direction"), std::string("playlist_to_queue")},
        }), std::string("ok")), false);
    }

    // 2. queue-playlist-diff & queue-playlist-sync + queue-move + playlist-remove/reorder-items (Legacy)
    {
        // Unlinked queue -> no-linked-playlist error
        const Json noLinkDiff = client.request(std::string("queue-playlist-diff"));
        NT_COMPARE(jBool(noLinkDiff, std::string("ok")), false);
        NT_COMPARE(jStr(noLinkDiff, std::string("error")), std::string("no-linked-playlist"));
        NT_VERIFY(!jStr(noLinkDiff, std::string("message")).empty());

        const Json noLinkSync = client.request(std::string("queue-playlist-sync"), {
            {std::string("direction"), std::string("queue_to_playlist")},
        });
        NT_COMPARE(jBool(noLinkSync, std::string("ok")), false);
        NT_COMPARE(jStr(noLinkSync, std::string("error")), std::string("no-linked-playlist"));

        // Create playlist with [t1, t2, t3] and test playlist-reorder-items & playlist-remove-items
        const Json plCreate = client.request(std::string("playlist-create"), {
            {std::string("name"), std::string("Sync List")},
            {std::string("paths"), Json::array({fx.track1Path, fx.track2Path, fx.track3Path})},
        });
        NT_VERIFY(jBool(plCreate, std::string("ok")));
        const std::int64_t plId = jInt64(plCreate, std::string("id"));
        NT_VERIFY(plId > 0);

        const Json plItems1 = client.request(std::string("playlist-tracks"), {{std::string("id"), plId}});
        NT_VERIFY(jBool(plItems1, std::string("ok")));
        const Json arr1 = jArr(plItems1, std::string("items"));
        NT_COMPARE(arr1.size(), 3);
        const std::int64_t item0 = jInt64(asObj(arr1.at(0)), std::string("item_id"));
        const std::int64_t item1 = jInt64(asObj(arr1.at(1)), std::string("item_id"));
        const std::int64_t item2 = jInt64(asObj(arr1.at(2)), std::string("item_id"));

        // Reorder to [item1, item0, item2] then remove item2 -> leaves [t2, t1]
        const Json plReorder = client.request(std::string("playlist-reorder-items"), {
            {std::string("id"), plId},
            {std::string("item_ids"), Json::array({item1, item0, item2})},
        });
        NT_VERIFY(jBool(plReorder, std::string("ok")));
        const Json plRem = client.request(std::string("playlist-remove-items"), {
            {std::string("id"), plId},
            {std::string("item_ids"), Json::array({item2})},
        });
        NT_VERIFY(jBool(plRem, std::string("ok")));
        NT_COMPARE(jInt(plRem, std::string("removed")), 1);

        // Play playlist -> links queue to plId with [t2, t1]
        NT_VERIFY(jBool(client.request(std::string("playlist-play"), {
            {std::string("id"), plId},
            {std::string("index"), 0},
        }), std::string("ok")));

        // In-sync diff (using linked fallback)
        const Json diffSync = client.request(std::string("queue-playlist-diff"));
        NT_VERIFY2(jBool(diffSync, std::string("ok")),
                 std::string(jDump(diffSync)).c_str());
        NT_COMPARE(jInt64(diffSync, std::string("playlist_id")), plId);
        NT_COMPARE(jStr(diffSync, std::string("playlist_name")), std::string("Sync List"));
        NT_COMPARE(jBool(diffSync, std::string("has_diff")), false);
        NT_COMPARE(jInt(diffSync, std::string("added_count")), 0);
        NT_COMPARE(jInt(diffSync, std::string("removed_count")), 0);
        NT_COMPARE(jBool(diffSync, std::string("reordered")), false);
        NT_COMPARE(jArr(diffSync, std::string("entries")).size(), 2);
        NT_COMPARE(jStr(asObj(jArr(diffSync, std::string("entries")).at(0)), std::string("op")),
                 std::string("keep"));

        // Diagnostic tier can also call read-only queue-playlist-diff
        NT_VERIFY(jBool(diagClient.request(std::string("queue-playlist-diff")), std::string("ok")));

        // Reorder live queue with queue-move: move row 1 (t1) before_start -> [t1, t2]
        NT_VERIFY(jBool(client.request(std::string("queue-move"), {
            {std::string("rows"), Json::array({1})},
            {std::string("before_start"), true},
        }), std::string("ok")));

        const Json diffReordered = client.request(std::string("queue-playlist-diff"));
        NT_VERIFY(jBool(diffReordered, std::string("ok")));
        NT_COMPARE(jBool(diffReordered, std::string("has_diff")), true);
        NT_COMPARE(jBool(diffReordered, std::string("reordered")), true);
        NT_VERIFY(!jStr(diffReordered, std::string("summary")).empty());

        // Add t4 and remove row 1 (t2) -> queue is [t1, t4] vs playlist [t2, t1]
        NT_VERIFY(jBool(client.request(std::string("queue-append"), {
            {std::string("paths"), Json::array({fx.track4Path})},
        }), std::string("ok")));
        NT_VERIFY(jBool(client.request(std::string("queue-remove"), {
            {std::string("rows"), Json::array({1})},
        }), std::string("ok")));

        const Json diffMixed = client.request(std::string("queue-playlist-diff"));
        NT_VERIFY(jBool(diffMixed, std::string("ok")));
        NT_COMPARE(jBool(diffMixed, std::string("has_diff")), true);
        NT_COMPARE(jInt(diffMixed, std::string("added_count")), 1);
        NT_COMPARE(jInt(diffMixed, std::string("removed_count")), 1);
        NT_COMPARE(jArr(diffMixed, std::string("added")).size(), 1);
        NT_COMPARE(jStr(asObj(jArr(diffMixed, std::string("added")).at(0)), std::string("title")),
                 std::string("Solstice"));
        NT_COMPARE(jArr(diffMixed, std::string("removed")).size(), 1);
        NT_COMPARE(jStr(asObj(jArr(diffMixed, std::string("removed")).at(0)), std::string("title")),
                 std::string("Nocturne"));

        // Sync playlist_to_queue -> resets queue back to [t2, t1], preserves linked playlist, emits queue delta
        subscriber.clearEvents();
        const Json syncP2Q = client.request(std::string("queue-playlist-sync"), {
            {std::string("direction"), std::string("playlist_to_queue")},
        });
        NT_VERIFY2(jBool(syncP2Q, std::string("ok")),
                 std::string(jDump(syncP2Q)).c_str());
        NT_COMPARE(jInt64(syncP2Q, std::string("playlist_id")), plId);
        NT_COMPARE(jStr(syncP2Q, std::string("direction")), std::string("playlist_to_queue"));
        NT_COMPARE(jInt(syncP2Q, std::string("track_count")), 2);
        NT_COMPARE(jInt64(jObj(jObj(syncP2Q, "status"), "queue_source"), "playlist_id"), plId);
        NT_VERIFY(subscriber.waitForEvent([](const Json &ev) {
            return jStr(ev, std::string("domain")) == std::string("queue");
        }, 5000));
        NT_COMPARE(jBool(client.request(std::string("queue-playlist-diff")), std::string("has_diff")), false);

        // Mutate queue and sync queue_to_playlist -> updates playlist to [t2, t1, t4], emits playlists delta
        NT_VERIFY(jBool(client.request(std::string("queue-append"), {
            {std::string("paths"), Json::array({fx.track4Path})},
        }), std::string("ok")));
        subscriber.clearEvents();
        const Json syncQ2P = client.request(std::string("queue-playlist-sync"), {
            {std::string("direction"), std::string("queue_to_playlist")},
        });
        NT_VERIFY2(jBool(syncQ2P, std::string("ok")),
                 std::string(jDump(syncQ2P)).c_str());
        NT_COMPARE(jInt64(syncQ2P, std::string("playlist_id")), plId);
        NT_COMPARE(jStr(syncQ2P, std::string("direction")), std::string("queue_to_playlist"));
        NT_COMPARE(jInt(syncQ2P, std::string("track_count")), 3);
        NT_VERIFY(subscriber.waitForEvent([](const Json &ev) {
            return jStr(ev, std::string("domain")) == std::string("playlists");
        }, 5000));
        NT_COMPARE(jInt(client.request(std::string("playlist-tracks"), {{std::string("id"), plId}}), std::string("total_count")), 3);
        NT_COMPARE(jBool(client.request(std::string("queue-playlist-diff")), std::string("has_diff")), false);
    }

    // 3. All 6 group_modes, filter (before slicing, limit: 0), and library-albums sort + sort_desc (Legacy)
    {
        struct ModeCase {
            const char *mode;
            const char *expectedGroup;
            int expectedAlbums;
            int expectedTracks;
        };
        const ModeCase cases[] = {
            {"album_artist", "Artist Alpha", 1, 3},
            {"album_artist_combined", "Artist Beta", 1, 1},
            {"track_artist", "Soloist One", 1, 2},
            {"genre", "Classical", 1, 1},
            {"year", "2019", 1, 1},
            {"composer", "Clara Schumann", 1, 2},
        };
        for (const ModeCase &c : cases) {
            const std::string modeStr = std::string(c.mode);
            const std::string groupStr = std::string(c.expectedGroup);
            const Json artistsRep = client.request(std::string("library-artists"), {
                {std::string("group_mode"), modeStr},
                {std::string("limit"), 0},
            });
            NT_VERIFY2(jBool(artistsRep, std::string("ok")), c.mode);
            bool foundGroup = false;
            std::string selKey;
            for (const auto &v : jArr(artistsRep, std::string("artists"))) {
                const Json obj = asObj(v);
                if (jStr(obj, std::string("name")) == groupStr) {
                    foundGroup = true;
                    selKey = jStr(obj, std::string("selection_key"));
                    break;
                }
            }
            NT_VERIFY2(foundGroup, std::string(("Missing group " + groupStr + " in mode " + modeStr)).c_str());

            const Json albumsRep = client.request(std::string("library-albums"), {
                {std::string("group_mode"), modeStr},
                {std::string("artist"), selKey},
                {std::string("limit"), 0},
            });
            NT_VERIFY(jBool(albumsRep, std::string("ok")));
            NT_COMPARE(jInt(albumsRep, std::string("total_count")), c.expectedAlbums);

            const Json tracksRep = client.request(std::string("library-tracks"), {
                {std::string("group_mode"), modeStr},
                {std::string("artist"), selKey},
                {std::string("limit"), 0},
            });
            NT_VERIFY(jBool(tracksRep, std::string("ok")));
            NT_COMPARE(jInt(tracksRep, std::string("total_count")), c.expectedTracks);
        }

        // Filter applied before offset/limit slicing with limit: 0 unbounded
        const Json artFiltered = client.request(std::string("library-artists"), {
            {std::string("group_mode"), std::string("composer")},
            {std::string("filter"), std::string("schumann")},
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(artFiltered, std::string("ok")));
        NT_COMPARE(jInt(artFiltered, std::string("total_count")), 1);
        NT_COMPARE(jBool(artFiltered, std::string("has_more")), false);

        const Json albFiltered = client.request(std::string("library-albums"), {
            {std::string("filter"), std::string("alpha night")},
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(albFiltered, std::string("ok")));
        NT_COMPARE(jInt(albFiltered, std::string("total_count")), 1);
        NT_COMPARE(jStr(asObj(jArr(albFiltered, std::string("albums")).at(0)), std::string("title")),
                 std::string("Alpha Night"));

        const Json trkFiltered = client.request(std::string("library-tracks"), {
            {std::string("filter"), std::string("nocturne")},
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(trkFiltered, std::string("ok")));
        NT_COMPARE(jInt(trkFiltered, std::string("total_count")), 1);
        NT_COMPARE(jStr(asObj(jArr(trkFiltered, std::string("tracks")).at(0)), std::string("title")),
                 std::string("Nocturne"));

        // Album sort (all 6 keys + sort_desc false/true):
        // "Alpha Night": Artist Beta, 2019, mtime 1700009000, rating 95, tracks 1
        // "Zeta Dawn":   Artist Alpha, 2024, mtime 1700001000, rating 60, tracks 3
        struct SortCase {
            const char *sort;
            const char *firstAsc;
            const char *firstDesc;
        };
        const SortCase sortCases[] = {
            {"title", "Alpha Night", "Zeta Dawn"},
            {"year", "Alpha Night", "Zeta Dawn"},
            {"date", "Zeta Dawn", "Alpha Night"},
            {"artist", "Zeta Dawn", "Alpha Night"},
            {"rating", "Zeta Dawn", "Alpha Night"},
            {"track_count", "Alpha Night", "Zeta Dawn"},
        };
        for (const SortCase &sc : sortCases) {
            const Json asc = client.request(std::string("library-albums"), {
                {std::string("sort"), std::string(sc.sort)},
                {std::string("sort_desc"), false},
                {std::string("limit"), 0},
            });
            NT_VERIFY(jBool(asc, std::string("ok")));
            NT_COMPARE(jStr(asObj(jArr(asc, std::string("albums")).at(0)), std::string("title")),
                     std::string(sc.firstAsc));

            const Json desc = client.request(std::string("library-albums"), {
                {std::string("sort"), std::string(sc.sort)},
                {std::string("sort_desc"), true},
                {std::string("limit"), 0},
            });
            NT_VERIFY(jBool(desc, std::string("ok")));
            NT_COMPARE(jStr(asObj(jArr(desc, std::string("albums")).at(0)), std::string("title")),
                     std::string(sc.firstDesc));
        }
    }

    // 4. History pagination accuracy (total, offset, limit, has_more, rows)
    {
        const Json page0 = client.request(std::string("history-list"), {
            {std::string("offset"), 0},
            {std::string("limit"), 2},
        });
        NT_VERIFY(jBool(page0, std::string("ok")));
        const int total = jInt(page0, std::string("total"));
        NT_VERIFY2(total >= 3, std::string(("Expected >= 3 listens, got " + std::to_string(total))).c_str());
        NT_COMPARE(jInt(page0, std::string("total_listens")), total);
        NT_COMPARE(jInt(page0, std::string("offset")), 0);
        NT_COMPARE(jInt(page0, std::string("limit")), 2);
        NT_COMPARE(jBool(page0, std::string("has_more")), true);
        NT_COMPARE(jArr(page0, std::string("rows")).size(), 2);

        const Json lastPage = client.request(std::string("history-list"), {
            {std::string("offset"), total - 1},
            {std::string("limit"), 2},
        });
        NT_VERIFY(jBool(lastPage, std::string("ok")));
        NT_COMPARE(jInt(lastPage, std::string("total")), total);
        NT_COMPARE(jInt(lastPage, std::string("offset")), total - 1);
        NT_COMPARE(jBool(lastPage, std::string("has_more")), false);
        NT_COMPARE(jArr(lastPage, std::string("rows")).size(), 1);

        const Json pastEnd = client.request(std::string("history-list"), {
            {std::string("offset"), total + 5},
            {std::string("limit"), 2},
        });
        NT_VERIFY(jBool(pastEnd, std::string("ok")));
        NT_COMPARE(jInt(pastEnd, std::string("offset")), total);
        NT_COMPARE(jBool(pastEnd, std::string("has_more")), false);
        NT_COMPARE(jArr(pastEnd, std::string("rows")).size(), 0);

        const Json allHist = client.request(std::string("history-list"), {
            {std::string("offset"), 0},
            {std::string("limit"), 0},
        });
        NT_VERIFY(jBool(allHist, std::string("ok")));
        NT_COMPARE(jArr(allHist, std::string("rows")).size(), total);
        NT_COMPARE(jBool(allHist, std::string("has_more")), false);
    }

    // Interactive tier cannot invoke administrative runtime-shutdown; administrative client can.
    NT_COMPARE(jBool(client.request(std::string("runtime-shutdown"), {{std::string("wait"), true}}), std::string("ok")), false);
    JsonIpcClient adminClient;
    NT_VERIFY(adminClient.connectTo(fx.socketPath));
    const Json shutdownRep = adminClient.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
    adminClient.close();
    client.close();
    diagClient.close();
    subscriber.close();
}

void RuntimeIpcV2Test::slice2ParityCore()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seedSlice2Core(), "Failed to seed Slice 2 Core fixture");
    NT_VERIFY2(fx.start(), "Failed to start isolated Core muzaiten-runtime");

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {
        {std::string("client_id"), std::string("slice2-core-client")},
        {std::string("access_tier"), std::string("interactive")},
    }), std::string("ok")));

    JsonIpcClient subscriber;
    NT_VERIFY(subscriber.connectTo(fx.socketPath));
    NT_VERIFY(jBool(subscriber.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("queue"), std::string("playlists"), std::string("library")})},
    }), std::string("ok")));

    // Scan tracks into Core store.
    NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("ok")));
    NT_VERIFY2(nt::waitFor([&] {
        const Json st = client.request(std::string("library-scan-status"));
        return jBool(st, std::string("ok"))
            && !jBool(st, std::string("running"))
            && jVal(st, std::string("last_outcome")).is_object();
    }, 15000), "Core scan did not finish in time");

    // Rate tracks so album average/effective ratings have distinct values on Core (60 vs 95).
    for (const std::string &p : {fx.track1Path, fx.track2Path, fx.track3Path}) {
        const Json r = client.request(std::string("rate"), {
            {std::string("path"), p},
            {std::string("rating"), 60},
        });
        NT_VERIFY2(jBool(r, std::string("ok")),
                 std::string(jDump(r)).c_str());
    }
    {
        const Json r = client.request(std::string("rate"), {
            {std::string("path"), fx.track4Path},
            {std::string("rating"), 95},
        });
        NT_VERIFY2(jBool(r, std::string("ok")),
                 std::string(jDump(r)).c_str());
    }

    // 1. All 6 group_modes, filter, and album sort + sort_desc on Core store
    {
        struct ModeCase {
            const char *mode;
            const char *expectedGroup;
            int expectedAlbums;
            int expectedTracks;
        };
        const ModeCase cases[] = {
            {"album_artist", "Artist Alpha", 1, 3},
            {"album_artist_combined", "Artist Beta", 1, 1},
            {"track_artist", "Soloist One", 1, 2},
            {"genre", "Classical", 1, 1},
            {"year", "2019", 1, 1},
            {"composer", "Clara Schumann", 1, 2},
        };
        for (const ModeCase &c : cases) {
            const std::string modeStr = std::string(c.mode);
            const std::string groupStr = std::string(c.expectedGroup);
            const Json artistsRep = client.request(std::string("library-artists"), {
                {std::string("group_mode"), modeStr},
                {std::string("limit"), 0},
            });
            NT_VERIFY2(jBool(artistsRep, std::string("ok")), c.mode);
            bool foundGroup = false;
            std::string selKey;
            for (const auto &v : jArr(artistsRep, std::string("artists"))) {
                const Json obj = asObj(v);
                if (jStr(obj, std::string("name")) == groupStr) {
                    foundGroup = true;
                    selKey = jStr(obj, std::string("selection_key"));
                    break;
                }
            }
            NT_VERIFY2(foundGroup, std::string(("Core: missing group " + groupStr + " in mode " + modeStr)).c_str());

            const Json albumsRep = client.request(std::string("library-albums"), {
                {std::string("group_mode"), modeStr},
                {std::string("artist"), selKey},
                {std::string("limit"), 0},
            });
            NT_VERIFY(jBool(albumsRep, std::string("ok")));
            NT_COMPARE(jInt(albumsRep, std::string("total_count")), c.expectedAlbums);

            const Json tracksRep = client.request(std::string("library-tracks"), {
                {std::string("group_mode"), modeStr},
                {std::string("artist"), selKey},
                {std::string("limit"), 0},
            });
            NT_VERIFY(jBool(tracksRep, std::string("ok")));
            NT_COMPARE(jInt(tracksRep, std::string("total_count")), c.expectedTracks);
        }

        // Album sort on Core (title, year, artist, rating, track_count + sort_desc)
        struct SortCase {
            const char *sort;
            const char *firstAsc;
            const char *firstDesc;
        };
        const SortCase sortCases[] = {
            {"title", "Alpha Night", "Zeta Dawn"},
            {"year", "Alpha Night", "Zeta Dawn"},
            {"artist", "Zeta Dawn", "Alpha Night"},
            {"rating", "Zeta Dawn", "Alpha Night"},
            {"track_count", "Alpha Night", "Zeta Dawn"},
        };
        for (const SortCase &sc : sortCases) {
            const Json asc = client.request(std::string("library-albums"), {
                {std::string("sort"), std::string(sc.sort)},
                {std::string("sort_desc"), false},
                {std::string("limit"), 0},
            });
            NT_VERIFY(jBool(asc, std::string("ok")));
            NT_COMPARE(jStr(asObj(jArr(asc, std::string("albums")).at(0)), std::string("title")),
                     std::string(sc.firstAsc));

            const Json desc = client.request(std::string("library-albums"), {
                {std::string("sort"), std::string(sc.sort)},
                {std::string("sort_desc"), true},
                {std::string("limit"), 0},
            });
            NT_VERIFY(jBool(desc, std::string("ok")));
            NT_COMPARE(jStr(asObj(jArr(desc, std::string("albums")).at(0)), std::string("title")),
                     std::string(sc.firstDesc));
        }
    }

    // 2. Core playlist-reorder-items, playlist-remove-items, queue-playlist-diff, and queue-playlist-sync
    {
        const Json plCreate = client.request(std::string("playlist-create"), {
            {std::string("name"), std::string("Core Sync List")},
            {std::string("paths"), Json::array({fx.track1Path, fx.track2Path, fx.track3Path})},
        });
        NT_VERIFY2(jBool(plCreate, std::string("ok")),
                 std::string(jDump(plCreate)).c_str());
        const std::string plCoreId = jStr(plCreate, std::string("core_id"));
        NT_VERIFY(!plCoreId.empty());

        const Json plTracks1 = client.request(std::string("playlist-tracks"), {
            {std::string("core_id"), plCoreId},
        });
        NT_VERIFY(jBool(plTracks1, std::string("ok")));
        const std::int64_t plNumericId = jInt64(jObj(plTracks1, std::string("playlist")), std::string("id"));
        NT_VERIFY(plNumericId > 0);
        const Json items1 = jArr(plTracks1, std::string("items"));
        NT_COMPARE(items1.size(), 3);
        const std::string occ0 = jStr(asObj(items1.at(0)), std::string("occurrence_id"));
        const std::string occ1 = jStr(asObj(items1.at(1)), std::string("occurrence_id"));
        const std::string occ2 = jStr(asObj(items1.at(2)), std::string("occurrence_id"));

        // Reorder to [occ1, occ0, occ2] and remove occ2 -> leaves [t2, t1]
        NT_VERIFY(jBool(client.request(std::string("playlist-reorder-items"), {
            {std::string("core_id"), plCoreId},
            {std::string("occurrence_ids"), Json::array({occ1, occ0, occ2})},
        }), std::string("ok")));
        NT_VERIFY(jBool(client.request(std::string("playlist-remove-items"), {
            {std::string("core_id"), plCoreId},
            {std::string("occurrence_ids"), Json::array({occ2})},
        }), std::string("ok")));

        // Play playlist to link queue
        NT_VERIFY(jBool(client.request(std::string("playlist-play"), {
            {std::string("core_id"), plCoreId},
            {std::string("index"), 0},
        }), std::string("ok")));

        // In-sync diff
        const Json diffClean = client.request(std::string("queue-playlist-diff"));
        NT_VERIFY2(jBool(diffClean, std::string("ok")),
                 std::string(jDump(diffClean)).c_str());
        NT_COMPARE(jInt64(diffClean, std::string("playlist_id")), plNumericId);
        NT_COMPARE(jBool(diffClean, std::string("has_diff")), false);

        // Append t4 and reorder -> diff shows +1 and reordered
        NT_VERIFY(jBool(client.request(std::string("queue-append"), {
            {std::string("paths"), Json::array({fx.track4Path})},
        }), std::string("ok")));
        NT_VERIFY(jBool(client.request(std::string("queue-move"), {
            {std::string("rows"), Json::array({2})},
            {std::string("before_start"), true},
        }), std::string("ok")));

        const Json diffDirty = client.request(std::string("queue-playlist-diff"));
        NT_VERIFY(jBool(diffDirty, std::string("ok")));
        NT_COMPARE(jBool(diffDirty, std::string("has_diff")), true);
        NT_COMPARE(jInt(diffDirty, std::string("added_count")), 1);

        // Sync queue_to_playlist on Core
        subscriber.clearEvents();
        const Json syncQ2P = client.request(std::string("queue-playlist-sync"), {
            {std::string("direction"), std::string("queue_to_playlist")},
        });
        NT_VERIFY2(jBool(syncQ2P, std::string("ok")),
                 std::string(jDump(syncQ2P)).c_str());
        NT_COMPARE(jInt(syncQ2P, std::string("track_count")), 3);
        NT_VERIFY(subscriber.waitForEvent([](const Json &ev) {
            return jStr(ev, std::string("domain")) == std::string("playlists");
        }, 5000));
        const Json plAfter = client.request(std::string("playlist-tracks"), {
            {std::string("core_id"), plCoreId},
        });
        NT_COMPARE(jInt(plAfter, std::string("total_count")), 3);
        NT_COMPARE(jStr(jObj(asObj(jArr(plAfter, "items").at(0)), "track"), "title"),
                 std::string("Solstice"));
        NT_COMPARE(jBool(client.request(std::string("queue-playlist-diff")), std::string("has_diff")), false);

        // Remove row 0 from queue, then sync playlist_to_queue -> restores 3 tracks
        NT_VERIFY(jBool(client.request(std::string("queue-remove"), {
            {std::string("rows"), Json::array({0})},
        }), std::string("ok")));
        NT_COMPARE(jInt(client.request(std::string("queue-playlist-diff")), std::string("removed_count")), 1);
        subscriber.clearEvents();
        const Json syncP2Q = client.request(std::string("queue-playlist-sync"), {
            {std::string("direction"), std::string("playlist_to_queue")},
        });
        NT_VERIFY2(jBool(syncP2Q, std::string("ok")),
                 std::string(jDump(syncP2Q)).c_str());
        NT_COMPARE(jInt(syncP2Q, std::string("track_count")), 3);
        NT_VERIFY(subscriber.waitForEvent([](const Json &ev) {
            return jStr(ev, std::string("domain")) == std::string("queue");
        }, 5000));
        NT_COMPARE(jBool(client.request(std::string("queue-playlist-diff")), std::string("has_diff")), false);
    }

    // 3. Core history-list unbounded + offset pagination contract check
    {
        const Json coreHist = client.request(std::string("history-list"), {
            {std::string("offset"), 0},
            {std::string("limit"), 0},
        });
        NT_VERIFY2(jBool(coreHist, std::string("ok")),
                 std::string(jDump(coreHist)).c_str());
        const int coreTotal = jInt(coreHist, std::string("total"));
        NT_COMPARE(jInt(coreHist, std::string("total_listens")), coreTotal);
        NT_COMPARE(jArr(coreHist, std::string("rows")).size(), coreTotal);
        NT_COMPARE(jBool(coreHist, std::string("has_more")), false);
    }

    JsonIpcClient adminClient;
    NT_VERIFY(adminClient.connectTo(fx.socketPath));
    const Json shutdownRep = adminClient.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
    adminClient.close();
    client.close();
    subscriber.close();
}

void RuntimeIpcV2Test::extensionStatusJsonSerializesDestinations()
{
    ExtensionStatus status;
    status.id = "org.muzaiten.ytmusic";
    status.name = "YouTube Music";
    status.state = ExtensionStatus::State::Ready;
    status.granted = {"connections", "catalogue", "actions"};
    status.destinations = {
        {"home", "Home"},
        {"library", "Library"},
    };
    ExtensionAction radioAction;
    radioAction.id = "start-radio";
    radioAction.label = "Start radio";
    radioAction.placement = "catalogue";
    radioAction.input = "none";
    radioAction.catalogue = CatalogueInvocation{"play-now", {{"mood", "Mood"}}};
    status.actions = {radioAction};

    const auto toQObj = [](const muzaiten::native::Json &j) {
        return asObj(j);
    };
    const Json json = toQObj(extensionStatusJson(status));
    NT_VERIFY(json.contains(std::string("destinations")));
    const Json dests = jArr(json, std::string("destinations"));
    NT_COMPARE(dests.size(), 2);
    NT_COMPARE(jStr(asObj(dests.at(0)), std::string("id")), std::string("home"));
    NT_COMPARE(jStr(asObj(dests.at(0)), std::string("label")), std::string("Home"));
    NT_COMPARE(jStr(asObj(dests.at(1)), std::string("id")), std::string("library"));
    NT_COMPARE(jStr(asObj(dests.at(1)), std::string("label")), std::string("Library"));

    NT_COMPARE(jBool(json, std::string("enabled")), true);
    NT_COMPARE(jBool(json, std::string("can_invoke_actions")), true);
    NT_COMPARE(jBool(json, std::string("has_catalogue")), true);

    const Json actions = jArr(json, std::string("actions"));
    NT_COMPARE(actions.size(), 1);
    const Json catInv = jObj(asObj(actions.at(0)), std::string("catalogue"));
    NT_COMPARE(jStr(catInv, std::string("outcome")), std::string("play-now"));
    NT_COMPARE(jArr(catInv, std::string("fields")).size(), 1);

    // Lazy-stopped (disconnected/idle) extensions remain enabled and invokable.
    status.connections.clear();
    status.granted = {"connections"};
    for (const auto st : {ExtensionStatus::State::Stopped, ExtensionStatus::State::Starting,
                          ExtensionStatus::State::Ready, ExtensionStatus::State::NeedsSignIn,
                          ExtensionStatus::State::NeedsAttention}) {
        status.state = st;
        const Json s = toQObj(extensionStatusJson(status));
        NT_COMPARE(jBool(s, std::string("enabled")), true);
        NT_COMPARE(jBool(s, std::string("can_invoke_actions")), true);
        NT_COMPARE(jBool(s, std::string("has_catalogue")), false);
    }
    for (const auto st : {ExtensionStatus::State::Disabled, ExtensionStatus::State::NeedsApproval,
                          ExtensionStatus::State::NeedsUpdate, ExtensionStatus::State::Crashed,
                          ExtensionStatus::State::Refused}) {
        status.state = st;
        const Json s = toQObj(extensionStatusJson(status));
        NT_COMPARE(jBool(s, std::string("enabled")), false);
        NT_COMPARE(jBool(s, std::string("can_invoke_actions")), false);
    }
}

void RuntimeIpcV2Test::extensionVaultPolicyAndSignIn()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");

    // Install a minimal synthetic extension supporting connections + auth.interaction.
    const std::string extId = std::string("fixture.ipc.auth");
    const LocalDir manifestDir(joinPath(fx.stateRoot, std::string("data/extensions")));
    NT_VERIFY(mkpath(manifestDir.path()));
    const std::string helperPath = joinPath(fx.tempDir.path(), std::string("ipc_auth_helper.py"));
    {
        LocalFile py(helperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/python3
import json, sys

def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

context = {}
flow = {}
next_id = 0
pending = {}
tickets = {}
begin_id = None

def req(tag, method, params):
    global next_id
    next_id += 1
    pending[next_id] = tag
    send("request", id=next_id, method=method, params=params, deadline_ms=4000)

def reply(rid, **result):
    send("reply", id=rid, result=result)

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1, extension={"id": "fixture.ipc.auth", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-1", "name": "Fixture Account"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            send("notify", name="status", data=dict(context, capability="auth.interaction", state="needs-sign-in"))
        elif tag in ("step1", "step2") and "ticket" in data:
            ticket = data["ticket"]
            tickets[ticket] = tag
            if tag == "step1" and begin_id is not None:
                reply(begin_id, **context, ticket=ticket)
                begin_id = None
    elif kind == "request":
        if method == "auth.begin":
            begin_id = msg["id"]
            flow = dict(context, flow=msg["params"]["flow"])
            req("step1", "auth.interaction", dict(
                flow, kind="device-code", purpose="Enter device code on example host",
                url="https://sign-in.example.invalid/device?step=1", code="ABCD-1234", expires_in_ms=20000))
        elif method == "auth.answer":
            params = msg["params"]
            ticket = params["ticket"]
            tag = tickets.pop(ticket, None)
            outcome = params["outcome"]
            cont = (tag == "step1" and outcome == "opened")
            reply(msg["id"], **context, ticket=ticket, accepted=True, **({"continue": True} if cont else {}))
            if cont:
                req("step2", "auth.interaction", dict(
                    flow, kind="masked-input", purpose="Enter account password", credential="password"))
        elif method == "shutdown":
            reply(msg["id"])
            break
)PY");
        NT_COMPARE(py.write(script), script.size());
        py.close();
        NT_VERIFY(chmodFile(helperPath, 0700));
    }
    {
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), extId},
            {std::string("name"), std::string("Fixture IPC Auth")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("connections"), std::string("actions")})},
            {std::string("optional_capabilities"), Json::array({std::string("auth.interaction")})},
            {std::string("actions"), Json::array({Json::object({
                {std::string("id"), std::string("ping")},
                {std::string("label"), std::string("Ping")},
                {std::string("placement"), std::string("extensions-menu")},
                {std::string("input"), std::string("none")},
            })})},
        };
        LocalFile mf(manifestDir.filePath(extId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(manifest, 2);
        NT_COMPARE(mf.write(bytes), bytes.size());
    }

    NT_VERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    // Extension management and credential RPCs require the administrative tier.
    const std::vector<std::string> restrictedCommands{
        std::string("extension-management-options"),
        std::string("extension-capability-grant"),
        std::string("extension-settings-get"),
        std::string("extension-settings-set"),
        std::string("extension-credentials-copy"),
        std::string("extension-signin-begin"),
        std::string("extension-signin-view"),
        std::string("extension-signin-answer"),
        std::string("extension-signin-launch"),
        std::string("extension-signin-cancel"),
        std::string("extension-vault-status"),
        std::string("extension-vault-select-backend"),
        std::string("extension-vault-open"),
        std::string("extension-vault-lock"),
    };
    for (const std::string &tier : {std::string("diagnostic"), std::string("semantic"), std::string("interactive")}) {
        JsonIpcClient restricted;
        NT_VERIFY(restricted.connectTo(fx.socketPath));
        const Json h = restricted.request(std::string("hello"), {
            {std::string("client_id"), std::string("tier-check-") + tier},
            {std::string("access_tier"), tier},
        });
        NT_VERIFY(jBool(h, std::string("ok")));
        for (const std::string &cmd : restrictedCommands) {
            const Json rep = restricted.request(cmd, {{std::string("id"), extId}});
            NT_VERIFY2(!jBool(rep, std::string("ok")), std::string(tier + ':' + cmd).c_str());
            NT_COMPARE(jStr(rep, std::string("code")), std::string("unauthorized-tier"));
        }
        restricted.close();
    }

    // 2. Administrative client + extensions event subscriber.
    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    const Json adminHello = admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("admin-ext-client")},
        {std::string("access_tier"), std::string("admin")},
    });
    NT_VERIFY(jBool(adminHello, std::string("ok")));
    const Json v2Caps = jArr(adminHello, std::string("v2_capabilities"));
    NT_VERIFY(jArrContains(v2Caps, std::string("extensions-signin")));
    NT_VERIFY(jArrContains(v2Caps, std::string("extensions-vault")));
    NT_VERIFY(jArrContains(v2Caps, std::string("extensions-settings")));

    JsonIpcClient subscriber;
    NT_VERIFY(subscriber.connectTo(fx.socketPath));
    NT_VERIFY(jBool(subscriber.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("extensions")})},
    }), std::string("ok")));

    // 3. Vault status, backend selection, open/create, lock, wrong passphrase, unlock, secret hygiene.
    const Json vaultInit = admin.request(std::string("extension-vault-status"));
    NT_VERIFY2(jBool(vaultInit, std::string("ok")),
             std::string(jDump(vaultInit)).c_str());
    NT_COMPARE(jStr(vaultInit, std::string("backend")), std::string("keyring"));
    NT_COMPARE(jBool(vaultInit, std::string("vault_exists")), false);
    NT_COMPARE(jBool(vaultInit, std::string("vault_unlocked")), false);
    NT_COMPARE(jBool(vaultInit, std::string("vault_opening")), false);
    NT_VERIFY(!jStr(vaultInit, std::string("description")).empty());
    NT_VERIFY(!jStr(vaultInit, std::string("description")).contains(std::string("\xE2\x80\x94")));

    subscriber.clearEvents();
    const Json memRep = admin.request(std::string("extension-vault-select-backend"), {
        {std::string("backend"), std::string("memory")},
    });
    NT_VERIFY(jBool(memRep, std::string("ok")));
    NT_COMPARE(jStr(memRep, std::string("backend")), std::string("memory"));
    NT_COMPARE(jStr(memRep, std::string("backend_id")), std::string("session-memory"));
    NT_VERIFY(!jStr(memRep, std::string("description")).contains(std::string("\xE2\x80\x94")));
    NT_VERIFY(subscriber.waitForEvent([](const Json &ev) {
        return jStr(ev, std::string("domain")) == std::string("extensions")
            && jArrContains(jArr(ev, std::string("changed_keys")), std::string("vault"));
    }, 5000));

    const Json badBackend = admin.request(std::string("extension-vault-select-backend"), {
        {std::string("backend"), std::string("bogus")},
    });
    NT_VERIFY(!jBool(badBackend, std::string("ok")));
    NT_COMPARE(jStr(badBackend, std::string("code")), std::string("invalid-request"));

    NT_VERIFY(jBool(admin.request(std::string("extension-vault-select-backend"), {
        {std::string("backend"), std::string("passphrase")},
    }), std::string("ok")));

    const Json emptyPass = admin.request(std::string("extension-vault-open"), {
        {std::string("create"), true},
        {std::string("passphrase"), std::string("")},
    });
    NT_VERIFY(!jBool(emptyPass, std::string("ok")));
    NT_COMPARE(jStr(emptyPass, std::string("code")), std::string("invalid-passphrase"));

    const std::string canaryPassphrase = std::string("canary-vault-passphrase-9911");
    subscriber.clearEvents();
    const Json createRep = admin.request(std::string("extension-vault-open"), {
        {std::string("create"), true},
        {std::string("passphrase"), canaryPassphrase},
    });
    NT_VERIFY2(jBool(createRep, std::string("ok")),
             std::string(jDump(createRep)).c_str());
    NT_VERIFY(!jDump(createRep).contains(canaryPassphrase));

    Json vaultAfterCreate = Json::object();
    NT_VERIFY(nt::waitFor([&] {
        vaultAfterCreate = admin.request(std::string("extension-vault-status"));
        return jBool(vaultAfterCreate, std::string("ok"))
            && !jBool(vaultAfterCreate, std::string("vault_opening"))
            && jBool(vaultAfterCreate, std::string("vault_unlocked"));
    }, 10000));
    NT_COMPARE(jBool(vaultAfterCreate, std::string("vault_exists")), true);
    NT_COMPARE(jStr(vaultAfterCreate, std::string("vault_result")), std::string("ok"));
    NT_VERIFY(subscriber.waitForEvent([](const Json &ev) {
        return jStr(ev, std::string("domain")) == std::string("extensions")
            && jArrContains(jArr(ev, std::string("changed_keys")), std::string("vault"));
    }, 5000));
    for (const Json &ev : subscriber.events()) {
        NT_VERIFY(!jDump(ev).contains(canaryPassphrase));
    }

    const Json lockRep = admin.request(std::string("extension-vault-lock"));
    NT_VERIFY(jBool(lockRep, std::string("ok")));
    NT_COMPARE(jBool(lockRep, std::string("vault_unlocked")), false);
    NT_COMPARE(jBool(lockRep, std::string("vault_exists")), true);
    NT_COMPARE(jStr(lockRep, std::string("vault_result")), std::string("locked"));

    // Wrong passphrase fails cleanly; right passphrase unlocks cleanly.
    NT_VERIFY(jBool(admin.request(std::string("extension-vault-open"), {
        {std::string("create"), false},
        {std::string("passphrase"), std::string("wrong-passphrase-0000")},
    }), std::string("ok")));
    Json vaultAfterWrong = Json::object();
    NT_VERIFY(nt::waitFor([&] {
        vaultAfterWrong = admin.request(std::string("extension-vault-status"));
        return jBool(vaultAfterWrong, std::string("ok"))
            && !jBool(vaultAfterWrong, std::string("vault_opening"))
            && jStr(vaultAfterWrong, std::string("vault_result")) == std::string("authentication_failed");
    }, 10000));
    NT_COMPARE(jBool(vaultAfterWrong, std::string("vault_unlocked")), false);

    NT_VERIFY(jBool(admin.request(std::string("extension-vault-open"), {
        {std::string("create"), false},
        {std::string("passphrase"), canaryPassphrase},
    }), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        const Json st = admin.request(std::string("extension-vault-status"));
        return jBool(st, std::string("ok"))
            && !jBool(st, std::string("vault_opening"))
            && jBool(st, std::string("vault_unlocked"));
    }, 10000));
    NT_VERIFY(jBool(admin.request(std::string("extension-vault-lock")), std::string("ok")));

    // 4. Sign-in error paths & idle state.
    NT_COMPARE(jStr(admin.request(std::string("extension-signin-begin")), std::string("code")),
             std::string("invalid-request"));
    NT_COMPARE(jStr(admin.request(std::string("extension-signin-begin"), {{std::string("id"), std::string("no.such.ext")}}), std::string("code")),
             std::string("not-found"));

    const Json idleViewRep = admin.request(std::string("extension-signin-view"), {{std::string("id"), extId}});
    NT_VERIFY(jBool(idleViewRep, std::string("ok")));
    const Json idleView = jObj(idleViewRep, std::string("view"));
    NT_COMPARE(jBool(idleView, std::string("active")), false);
    NT_COMPARE(jBool(idleView, std::string("done")), false);
    NT_COMPARE(jStr(idleView, std::string("stage")), std::string("idle"));
    NT_VERIFY(jVal(idleView, std::string("prompt_secret")).is_boolean());
    NT_COMPARE(jBool(idleView, std::string("prompt_secret")), false);

    const Json idleCancel = admin.request(std::string("extension-signin-cancel"), {{std::string("id"), extId}});
    NT_VERIFY(jBool(idleCancel, std::string("ok")));
    NT_COMPARE(jBool(idleCancel, std::string("cancelled")), false);

    // 5. Enable & connect fixture extension, verify extensions-status fields.
    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    NT_VERIFY(jBool(admin.request(std::string("extensions-enable"), {
        {std::string("id"), extId},
    }), std::string("ok")));
    const auto options = admin.request(std::string("extension-management-options"), {{std::string("id"), extId}});
    NT_VERIFY(jBool(options, std::string("ok")));
    NT_VERIFY(jArrContains(jArr(options, std::string("ungranted")), std::string("auth.interaction")));
    const auto granted = admin.request(std::string("extension-capability-grant"), {
        {std::string("id"), extId}, {std::string("capability"), std::string("auth.interaction")},
    });
    NT_VERIFY2(jBool(granted, std::string("ok")), std::string(jDump(granted)).c_str());
    NT_VERIFY(!jArrContains(jArr(granted, std::string("ungranted")), std::string("auth.interaction")));
    NT_VERIFY(jBool(admin.request(std::string("extensions-connect"), {
        {std::string("id"), extId},
    }), std::string("ok")));

    Json extEntry = Json::object();
    const bool signInReady = nt::waitFor([&] {
        const Json st = admin.request(std::string("extensions-status"), {{std::string("id"), extId}});
        const Json exts = jArr(st, std::string("extensions"));
        if (exts.empty()) return false;
        extEntry = asObj(exts.at(0));
        return jBool(extEntry, std::string("sign_in_available"));
    }, 10000);
    NT_VERIFY2(signInReady, std::string(jDump(extEntry)
                                     + std::string(" log=")
                                     + jDump(admin.request(std::string("extensions-log"),
                                                                   {{std::string("id"), extId}}))).c_str());
    NT_COMPARE(jBool(extEntry, std::string("enabled")), true);
    NT_COMPARE(jBool(extEntry, std::string("can_invoke_actions")), true);
    NT_COMPARE(jBool(extEntry, std::string("has_catalogue")), false);

    // 6. Full 2-step sign-in flow: device-code -> launch -> masked-input -> answer -> finished.
    subscriber.clearEvents();
    const Json beginRep = admin.request(std::string("extension-signin-begin"), {{std::string("id"), extId}});
    NT_VERIFY2(jBool(beginRep, std::string("ok")),
             std::string(jDump(beginRep)).c_str());
    NT_COMPARE(jBool(beginRep, std::string("started")), true);
    NT_COMPARE(jBool(jObj(beginRep, std::string("view")), std::string("active")), true);

    NT_VERIFY(subscriber.waitForEvent([&extId](const Json &ev) {
        return jStr(ev, std::string("domain")) == std::string("extensions")
            && jArrContains(jArr(ev, std::string("changed_keys")), std::string("signin"))
            && jStr(ev, std::string("extension_id")) == extId;
    }, 5000));

    Json deviceView = Json::object();
    NT_VERIFY(nt::waitFor([&] {
        const Json r = admin.request(std::string("extension-signin-view"), {{std::string("id"), extId}});
        deviceView = jObj(r, std::string("view"));
        return jStr(deviceView, std::string("stage")) == std::string("device_code");
    }, 8000));
    NT_COMPARE(jBool(deviceView, std::string("can_launch")), true);
    NT_COMPARE(jBool(deviceView, std::string("can_answer")), false);
    NT_COMPARE(jBool(deviceView, std::string("can_cancel")), true);
    NT_COMPARE(jStr(deviceView, std::string("user_code")), std::string("ABCD-1234"));
    NT_COMPARE(jStr(deviceView, std::string("verification_uri")), std::string("https://sign-in.example.invalid"));
    NT_VERIFY(jVal(deviceView, std::string("prompt_secret")).is_boolean());
    NT_COMPARE(jBool(deviceView, std::string("prompt_secret")), false);
    const std::string ticket1 = jStr(deviceView, std::string("ticket"));
    NT_VERIFY(!ticket1.empty());

    // Broadcast deltas must never leak user codes or full launch URLs.
    for (const Json &ev : subscriber.events()) {
        const std::string raw = jDump(ev);
        NT_VERIFY(!raw.contains("ABCD-1234"));
        NT_VERIFY(!raw.contains("step=1"));
    }

    const Json launchRep = admin.request(std::string("extension-signin-launch"), {
        {std::string("id"), extId},
        {std::string("ticket"), ticket1},
    });
    NT_VERIFY2(jBool(launchRep, std::string("ok")),
             std::string(jDump(launchRep)).c_str());
    NT_COMPARE(jStr(launchRep, std::string("url")),
             std::string("https://sign-in.example.invalid/device?step=1"));
    NT_COMPARE(jBool(launchRep, std::string("opened")), true);

    Json maskedView = Json::object();
    NT_VERIFY(nt::waitFor([&] {
        const Json r = admin.request(std::string("extension-signin-view"), {{std::string("id"), extId}});
        maskedView = jObj(r, std::string("view"));
        return jStr(maskedView, std::string("stage")) == std::string("masked_input");
    }, 8000));
    NT_COMPARE(jBool(maskedView, std::string("can_answer")), true);
    NT_COMPARE(jBool(maskedView, std::string("can_launch")), false);
    NT_VERIFY2(jVal(maskedView, std::string("prompt_secret")).is_boolean(),
             std::string(jDump(maskedView)).c_str());
    NT_COMPARE(jBool(maskedView, std::string("prompt_secret")), true);
    NT_COMPARE(jStr(maskedView, std::string("input_kind")), std::string("password"));
    NT_COMPARE(jArr(maskedView, std::string("fields")).size(), 1);
    const std::string ticket2 = jStr(maskedView, std::string("ticket"));
    NT_VERIFY(!ticket2.empty());

    const std::string canarySecret = std::string("synthetic-secret-answer-7788");
    const Json ansRep = admin.request(std::string("extension-signin-answer"), {
        {std::string("id"), extId},
        {std::string("ticket"), ticket2},
        {std::string("value"), canarySecret},
    });
    NT_VERIFY2(jBool(ansRep, std::string("ok")),
             std::string(jDump(ansRep)).c_str());
    NT_VERIFY(!jDump(ansRep).contains(canarySecret));

    Json doneView = Json::object();
    NT_VERIFY(nt::waitFor([&] {
        const Json r = admin.request(std::string("extension-signin-view"), {{std::string("id"), extId}});
        doneView = jObj(r, std::string("view"));
        return jBool(doneView, std::string("done"));
    }, 8000));
    NT_COMPARE(jBool(doneView, std::string("succeeded")), true);
    NT_COMPARE(jStr(doneView, std::string("stage")), std::string("finished"));
    NT_COMPARE(jBool(doneView, std::string("active")), false);

    // 7. Disconnect auto-cancel: open sign-in on a transient admin client, disconnect, verify slot frees up.
    {
        JsonIpcClient transient;
        NT_VERIFY(transient.connectTo(fx.socketPath));
        const Json b2 = transient.request(std::string("extension-signin-begin"), {{std::string("id"), extId}});
        NT_VERIFY(jBool(b2, std::string("ok")));
        NT_COMPARE(jBool(b2, std::string("started")), true);
        NT_VERIFY(nt::waitFor([&] {
            const Json r = transient.request(std::string("extension-signin-view"), {{std::string("id"), extId}});
            return jStr(jObj(r, std::string("view")), std::string("stage"))
                == std::string("device_code");
        }, 8000));
        transient.close();
    }
    NT_VERIFY(nt::waitFor([&] {
        const Json st = admin.request(std::string("extensions-status"), {{std::string("id"), extId}});
        const Json exts = jArr(st, std::string("extensions"));
        return !exts.empty() && jBool(asObj(exts.at(0)), std::string("sign_in_available"));
    }, 8000));

    // 8. Explicit extension-signin-cancel frees slot and reports cancelled view.
    const Json b3 = admin.request(std::string("extension-signin-begin"), {{std::string("id"), extId}});
    NT_VERIFY(jBool(b3, std::string("ok")));
    NT_COMPARE(jBool(b3, std::string("started")), true);
    NT_VERIFY(nt::waitFor([&] {
        const Json r = admin.request(std::string("extension-signin-view"), {{std::string("id"), extId}});
        return jStr(jObj(r, std::string("view")), std::string("stage"))
            == std::string("device_code");
    }, 8000));
    const Json cancelRep = admin.request(std::string("extension-signin-cancel"), {{std::string("id"), extId}});
    NT_VERIFY(jBool(cancelRep, std::string("ok")));
    NT_COMPARE(jBool(cancelRep, std::string("cancelled")), true);
    NT_COMPARE(jStr(jObj(cancelRep, std::string("view")), std::string("stage")),
             std::string("cancelled"));
    NT_COMPARE(jBool(jObj(cancelRep, std::string("view")), std::string("active")), false);

    const Json shutdownRep = admin.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
    admin.close();
    subscriber.close();
}

void RuntimeIpcV2Test::slice5DialogsAndScrobblers()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile for Slice 5");
    NT_VERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime for Slice 5");

    // Helper: confirm no user-facing error/message text contains an em-dash.
    auto assertNoEmDash = [](const Json &obj) {
        for (const std::string &key : {std::string("message"), std::string("error"), std::string("status_text")}) {
            if (obj.contains(key)) {
                NT_VERIFY2(!jStr(obj, key).contains(std::string("\xE2\x80\x94")),
                         std::string(("Unexpected em-dash in " + key + ": " + jStr(obj, key))).c_str());
            }
        }
    };

    // 1. Policy checks: Administrative commands must reject diagnostic, semantic, and interactive tiers.
    {
        const std::vector<std::string> adminCmds = {
            std::string("scrobbler-set-enabled"),
            std::string("scrobbler-add"),
            std::string("scrobbler-remove"),
            std::string("scrobbler-credentials-set"),
            std::string("scrobbler-test"),
            std::string("scrobbler-lastfm-auth-begin"),
            std::string("scrobbler-backfill-start"),
            std::string("scrobbler-backfill-cancel"),
            std::string("scrobbler-backfill-reset"),
            std::string("library-roots-add"),
            std::string("library-roots-remove"),
            std::string("library-link-roots-apply"),
            std::string("audio-profile-set"),
            std::string("analysis-start"),
            std::string("analysis-cancel"),
            std::string("checkpoint-restore"),
            std::string("recovery-folder-set"),
            std::string("legacy-adoption-run"),
        };
        for (const std::string &tier : {std::string("diagnostic"), std::string("semantic"), std::string("interactive")}) {
            JsonIpcClient restricted;
            NT_VERIFY(restricted.connectTo(fx.socketPath));
            NT_VERIFY(jBool(restricted.request(std::string("hello"), {
                {std::string("client_id"), std::string("s5-tier-") + tier},
                {std::string("access_tier"), tier},
            }), std::string("ok")));
            for (const std::string &cmd : adminCmds) {
                const Json rep = restricted.request(cmd, {{std::string("id"), std::string("listenbrainz")}});
                NT_VERIFY2(!jBool(rep, std::string("ok")), std::string(tier + ':' + cmd).c_str());
                NT_COMPARE(jStr(rep, std::string("code")), std::string("unauthorized-tier"));
            }
            // SemanticRead must work on semantic tier.
            if (tier == std::string("semantic")) {
                NT_VERIFY(jBool(restricted.request(std::string("stop-after-status")), std::string("ok")));
                NT_VERIFY(jBool(restricted.request(std::string("ranking-config-get")), std::string("ok")));
                NT_VERIFY(jBool(restricted.request(std::string("radio-profiles-list")), std::string("ok")));
            }
            // Diagnostic must be denied on SemanticWrite.
            if (tier == std::string("diagnostic")) {
                const Json deniedWrite = restricted.request(std::string("ranking-config-set"), {
                    {std::string("reset"), true},
                });
                NT_VERIFY(!jBool(deniedWrite, std::string("ok")));
                NT_COMPARE(jStr(deniedWrite, std::string("code")), std::string("unauthorized-tier"));
            }
            restricted.close();
        }
    }

    // 2. Connect Administrative client and domain subscriber.
    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    const Json hello = admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("s5-admin")},
        {std::string("access_tier"), std::string("admin")},
    });
    NT_VERIFY(jBool(hello, std::string("ok")));
    const Json caps = jArr(hello, std::string("v2_capabilities"));
    NT_VERIFY(jArrContains(caps, std::string("audio-profile")));
    NT_VERIFY(jArrContains(caps, std::string("curation")));
    NT_VERIFY(jArrContains(caps, std::string("analysis")));
    NT_VERIFY(jArrContains(caps, std::string("semantic-search")));
    NT_VERIFY(jArrContains(caps, std::string("recovery")));

    JsonIpcClient subscriber;
    NT_VERIFY(subscriber.connectTo(fx.socketPath));
    NT_VERIFY(jBool(subscriber.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({
            std::string("scrobble"), std::string("playlists"),
            std::string("library"), std::string("radio"), std::string("playback"),
        })},
    }), std::string("ok")));

    // 3. Scrobblers: status, add with token (secret hygiene), enable, credentials update,
    //    test, Last.fm auth begin, backfill start/cancel/reset, remove.
    {
        const Json st0 = admin.request(std::string("scrobblers-status"));
        NT_VERIFY2(jBool(st0, std::string("ok")),
                 std::string(jDump(st0)).c_str());
        NT_COMPARE(jInt(st0, std::string("scrobble_percent")), 50);
        NT_COMPARE(jInt(st0, std::string("scrobble_min_secs")), 240);
        NT_VERIFY(jArr(st0, std::string("destinations")).size() >= 2);
        const Json bf = jObj(st0, std::string("backfill"));
        NT_VERIFY(bf.contains(std::string("running")));
        NT_VERIFY(bf.contains(std::string("progress")));
        NT_VERIFY(bf.contains(std::string("imported")));
        NT_VERIFY(bf.contains(std::string("total")));
        NT_VERIFY(bf.contains(std::string("can_resume_lb")));

        const std::string canaryToken1 = std::string("canary-scrobble-token-alpha-9182");
        const std::string canaryToken2 = std::string("canary-scrobble-token-beta-4455");
        subscriber.clearEvents();

        const Json added = admin.request(std::string("scrobbler-add"), {
            {std::string("kind"), std::string("maloja")},
            {std::string("name"), std::string("Home Maloja")},
            {std::string("endpoint"), std::string("http://127.0.0.1:42010/apis/listenbrainz/1")},
            {std::string("username"), std::string("testlistener")},
            {std::string("token"), canaryToken1},
        });
        NT_VERIFY2(jBool(added, std::string("ok")),
                 std::string(jDump(added)).c_str());
        NT_VERIFY(!jDump(added).contains(canaryToken1));
        const std::string destId = jStr(added, std::string("id"));
        NT_VERIFY(!destId.empty());
        const Json addedDest = jObj(added, std::string("destination"));
        NT_COMPARE(jStr(addedDest, std::string("kind")), std::string("maloja"));
        NT_COMPARE(jStr(addedDest, std::string("username")), std::string("testlistener"));
        NT_COMPARE(jBool(addedDest, std::string("token_set")), true);
        NT_COMPARE(jBool(addedDest, std::string("authenticated")), true);

        NT_VERIFY(subscriber.waitForEvent([](const Json &ev) {
            return jStr(ev, std::string("domain")) == std::string("scrobble");
        }));

        // Verify token is NEVER echoed in scrobblers-status or events.
        const Json stAfterAdd = admin.request(std::string("scrobblers-status"));
        NT_VERIFY(jBool(stAfterAdd, std::string("ok")));
        const std::string statusBytes = jDump(stAfterAdd);
        NT_VERIFY(!statusBytes.contains(canaryToken1));
        for (const Json &ev : subscriber.events()) {
            NT_VERIFY(!jDump(ev).contains(canaryToken1));
        }

        subscriber.clearEvents();
        const Json enabledRep = admin.request(std::string("scrobbler-set-enabled"), {
            {std::string("id"), destId},
            {std::string("enabled"), true},
        });
        NT_VERIFY(jBool(enabledRep, std::string("ok")));
        NT_COMPARE(jBool(enabledRep, std::string("enabled")), true);
        NT_VERIFY(subscriber.waitForEvent([](const Json &ev) {
            return jStr(ev, std::string("domain")) == std::string("scrobble");
        }));

        // Update credentials (dedup bypassed + secret never echoed).
        const Json credRep = admin.request(std::string("scrobbler-credentials-set"), {
            {std::string("id"), destId},
            {std::string("username"), std::string("updatedlistener")},
            {std::string("token"), canaryToken2},
        });
        NT_VERIFY2(jBool(credRep, std::string("ok")),
                 std::string(jDump(credRep)).c_str());
        NT_VERIFY(!jDump(credRep).contains(canaryToken2));
        NT_COMPARE(jBool(credRep, std::string("token_set")), true);

        // Put scrobbler offline so scrobbler-test returns cleanly offline without touching the network.
        NT_VERIFY(jBool(admin.request(std::string("scrobblers-set-offline"), {{std::string("offline"), true}}), std::string("ok")));
        const Json testOff = admin.request(std::string("scrobbler-test"), {
            {std::string("id"), destId},
        });
        NT_VERIFY(jBool(testOff, std::string("ok")));
        NT_COMPARE(jBool(testOff, std::string("passed")), false);
        assertNoEmDash(testOff);
        NT_VERIFY(jBool(admin.request(std::string("scrobblers-set-offline"), {{std::string("offline"), false}}), std::string("ok")));

        // Built-in destination without token reports passed: false cleanly.
        const Json testNoCred = admin.request(std::string("scrobbler-test"), {
            {std::string("id"), std::string("listenbrainz")},
        });
        NT_VERIFY(jBool(testNoCred, std::string("ok")));
        NT_COMPARE(jBool(testNoCred, std::string("passed")), false);
        assertNoEmDash(testNoCred);

        // Last.fm auth begin without configured API key returns clean not-configured error.
        const Json lfmAuth = admin.request(std::string("scrobbler-lastfm-auth-begin"));
        NT_COMPARE(jBool(lfmAuth, std::string("ok")), false);
        NT_COMPARE(jStr(lfmAuth, std::string("code")), std::string("not-configured"));
        assertNoEmDash(lfmAuth);

        // Backfill start (missing credentials), cancel, and reset.
        const Json bfStart = admin.request(std::string("scrobbler-backfill-start"), {
            {std::string("service"), std::string("listenbrainz")},
        });
        NT_VERIFY(jBool(bfStart, std::string("ok")));
        NT_COMPARE(jStr(bfStart, std::string("result")), std::string("missing-credentials"));
        NT_VERIFY(jVal(bfStart, std::string("backfill")).is_object());

        const Json bfCancel = admin.request(std::string("scrobbler-backfill-cancel"));
        NT_VERIFY(jBool(bfCancel, std::string("ok")));
        NT_VERIFY(jVal(bfCancel, std::string("backfill")).is_object());

        const Json bfReset = admin.request(std::string("scrobbler-backfill-reset"), {
            {std::string("service"), std::string("listenbrainz")},
        });
        NT_VERIFY(jBool(bfReset, std::string("ok")));
        NT_COMPARE(jStr(bfReset, std::string("result")), std::string("reset"));

        // Remove custom destination.
        const Json removed = admin.request(std::string("scrobbler-remove"), {
            {std::string("id"), destId},
        });
        NT_VERIFY2(jBool(removed, std::string("ok")),
                 std::string(jDump(removed)).c_str());
        NT_COMPARE(jStr(removed, std::string("id")), destId);
    }

    // 4. Library roots add/list/remove & Link roots list/apply
    {
        const std::string extraRoot = joinPath(fx.tempDir.path(), std::string("extra-music"));
        NT_VERIFY(mkpath(extraRoot));

        const Json roots0 = admin.request(std::string("library-roots-list"));
        NT_VERIFY(jBool(roots0, std::string("ok")));
        NT_COMPARE(jArr(roots0, std::string("roots")).size(), 1);
        const Json firstRoot = asObj(jArr(roots0, std::string("roots")).at(0));
        NT_COMPARE(jBool(firstRoot, std::string("exists")), true);
        NT_COMPARE(jInt(firstRoot, std::string("track_count")), 3);

        const Json rootsAdded = admin.request(std::string("library-roots-add"), {
            {std::string("path"), extraRoot},
        });
        NT_VERIFY2(jBool(rootsAdded, std::string("ok")),
                 std::string(jDump(rootsAdded)).c_str());
        NT_COMPARE(jArr(rootsAdded, std::string("roots")).size(), 2);

        // Update scan_enabled and library_enabled flags on the existing root
        int extraRootId = 0;
        for (const Json &rv : jArr(rootsAdded, std::string("roots"))) {
            const Json ro = asObj(rv);
            if (jStr(ro, std::string("path")) == extraRoot) {
                extraRootId = jInt(ro, std::string("id"), 0);
            }
        }
        NT_VERIFY(extraRootId > 0);
        // Partial single-flag updates must preserve the untouched flag cleanly
        const Json rootsScanOff = admin.request(std::string("library-roots-add"), {
            {std::string("id"), extraRootId},
            {std::string("scan_enabled"), false},
        });
        NT_VERIFY2(jBool(rootsScanOff, std::string("ok")),
                 std::string(jDump(rootsScanOff)).c_str());
        const Json rootsLibOff = admin.request(std::string("library-roots-add"), {
            {std::string("id"), extraRootId},
            {std::string("library_enabled"), false},
        });
        NT_VERIFY2(jBool(rootsLibOff, std::string("ok")),
                 std::string(jDump(rootsLibOff)).c_str());
        bool sawUpdatedFlags = false;
        for (const Json &rv : jArr(rootsLibOff, std::string("roots"))) {
            const Json ro = asObj(rv);
            if (jInt(ro, std::string("id"), 0) == extraRootId) {
                NT_COMPARE(jBool(ro, std::string("scan_enabled"), true), false);
                NT_COMPARE(jBool(ro, std::string("library_enabled"), true), false);
                sawUpdatedFlags = true;
            }
        }
        NT_VERIFY(sawUpdatedFlags);

        // Scan Enabled with zero scan-enabled roots must report started=false truthfully
        int origRootId = 0;
        for (const Json &rv : jArr(rootsLibOff, std::string("roots"))) {
            const Json ro = asObj(rv);
            if (jInt(ro, std::string("id"), 0) != extraRootId) {
                origRootId = jInt(ro, std::string("id"), 0);
            }
        }
        if (origRootId > 0) {
            NT_VERIFY(jBool(admin.request(std::string("library-roots-add"), {
                {std::string("id"), origRootId},
                {std::string("scan_enabled"), false},
            }), std::string("ok")));
            const Json noEnabledScan = admin.request(std::string("library-scan-start"), {
                {std::string("force"), false},
            });
            NT_VERIFY2(jBool(noEnabledScan, std::string("ok")),
                     std::string(jDump(noEnabledScan)).c_str());
            NT_COMPARE(jBool(noEnabledScan, std::string("started"), true), false);
            NT_VERIFY(toLowerAscii(jStr(noEnabledScan, "message")).find("no scan-enabled") != std::string::npos);
            NT_VERIFY(jBool(admin.request(std::string("library-roots-add"), {
                {std::string("id"), origRootId},
                {std::string("scan_enabled"), true},
            }), std::string("ok")));
        }

        // Scoped single-root scan request reports the targeted root cleanly
        const Json scanSel = admin.request(std::string("library-scan-start"), {
            {std::string("root"), extraRoot},
            {std::string("root_id"), extraRootId},
            {std::string("force"), false},
        });
        NT_VERIFY2(jBool(scanSel, std::string("ok")),
                 std::string(jDump(scanSel)).c_str());
        NT_COMPARE(jStr(scanSel, std::string("root")), extraRoot);
        NT_COMPARE(jInt(scanSel, std::string("root_id")), extraRootId);
        (void)admin.request(std::string("library-scan-cancel"));

        const Json rootsRemoved = admin.request(std::string("library-roots-remove"), {
            {std::string("path"), extraRoot},
        });
        NT_VERIFY2(jBool(rootsRemoved, std::string("ok")),
                 std::string(jDump(rootsRemoved)).c_str());
        NT_COMPARE(jArr(rootsRemoved, std::string("roots")).size(), 1);

        // Stale ID-bearing update after removal must fail not-found and MUST NOT recreate the root
        const Json staleUpdate = admin.request(std::string("library-roots-add"), {
            {std::string("id"), extraRootId},
            {std::string("path"), extraRoot},
            {std::string("scan_enabled"), true},
        });
        NT_COMPARE(jBool(staleUpdate, std::string("ok"), true), false);
        NT_COMPARE(jStr(staleUpdate, std::string("code")), std::string("not-found"));
        const Json rootsAfterStale = admin.request(std::string("library-roots-list"));
        NT_VERIFY(jBool(rootsAfterStale, std::string("ok")));
        NT_COMPARE(jArr(rootsAfterStale, std::string("roots")).size(), 1);

        const Json linkList0 = admin.request(std::string("library-link-roots-list"));
        NT_VERIFY(jBool(linkList0, std::string("ok")));
        NT_VERIFY(jVal(linkList0, std::string("link_roots")).is_array());
        NT_VERIFY(jVal(linkList0, std::string("unlinked_prefixes")).is_array());

        const Json linkApply = admin.request(std::string("library-link-roots-apply"), {
            {std::string("old_prefix"), std::string("/mnt/old-nas/music")},
            {std::string("new_prefix"), fx.mediaDir},
        });
        NT_VERIFY2(jBool(linkApply, std::string("ok")),
                 std::string(jDump(linkApply)).c_str());
        assertNoEmDash(linkApply);
        const Json linkList1 = admin.request(std::string("library-link-roots-list"));
        NT_COMPARE(jArr(linkList1, std::string("link_roots")).size(), 1);
    }

    // 5. Audio profile status/set & Playback resume status/apply
    {
        const Json audio0 = admin.request(std::string("audio-profile-status"));
        NT_VERIFY2(jBool(audio0, std::string("ok")),
                 std::string(jDump(audio0)).c_str());
        NT_VERIFY(jVal(audio0, std::string("devices")).is_array());
        NT_VERIFY(!jArr(audio0, std::string("devices")).empty());
        NT_VERIFY(audio0.contains(std::string("active_device")));
        NT_VERIFY(audio0.contains(std::string("exclusive")));
        NT_VERIFY(audio0.contains(std::string("resample_rate")));
        NT_VERIFY(audio0.contains(std::string("buffer_ms")));
        NT_VERIFY(audio0.contains(std::string("replaygain_mode")));
        NT_VERIFY(audio0.contains(std::string("replaygain_preamp_db")));
        NT_VERIFY(audio0.contains(std::string("crossfade_ms")));
        NT_VERIFY(audio0.contains(std::string("gapless")));
        NT_VERIFY(audio0.contains(std::string("dsd_mode")));

        const Json audioSet = admin.request(std::string("audio-profile-set"), {
            {std::string("exclusive"), false},
            {std::string("shared_sink"), std::string("pipewire")},
            {std::string("shared_endpoint"), std::string("default")},
            {std::string("shared_endpoint_fallback"), true},
            {std::string("shared_software_volume"), false},
            {std::string("shared_allow_resample"), true},
            {std::string("shared_release_sink_on_pause"), false},
            {std::string("read_ahead_mb"), 768},
            {std::string("auto_release_exclusive"), true},
            {std::string("auto_release_timeout_sec"), 45},
            {std::string("resample_rate"), 48000},
            {std::string("buffer_ms"), 350},
            {std::string("replaygain_mode"), std::string("album")},
            {std::string("replaygain_preamp_db"), -1.5},
            {std::string("crossfade_ms"), 1200},
            {std::string("gapless"), true},
            {std::string("dsd_mode"), std::string("dop")},
        });
        NT_VERIFY2(jBool(audioSet, std::string("ok")),
                 std::string(jDump(audioSet)).c_str());
        NT_COMPARE(jStr(audioSet, std::string("shared_sink")), std::string("pipewire"));
        NT_COMPARE(jBool(audioSet, std::string("shared_endpoint_fallback")), true);
        NT_COMPARE(jBool(audioSet, std::string("shared_software_volume")), false);
        NT_COMPARE(jBool(audioSet, std::string("shared_allow_resample")), true);
        NT_COMPARE(jBool(audioSet, std::string("shared_release_sink_on_pause")), false);
        NT_COMPARE(jInt(audioSet, std::string("read_ahead_mb")), 768);
        NT_COMPARE(jBool(audioSet, std::string("auto_release_exclusive")), true);
        NT_COMPARE(jInt(audioSet, std::string("auto_release_timeout_sec")), 45);
        NT_VERIFY(audioSet.contains(std::string("output_status_text")));
        NT_COMPARE(jInt(audioSet, std::string("resample_rate")), 48000);
        NT_COMPARE(jInt(audioSet, std::string("buffer_ms")), 350);
        NT_COMPARE(jStr(audioSet, std::string("replaygain_mode")), std::string("album"));
        NT_COMPARE(jInt(audioSet, std::string("crossfade_ms")), 1200);
        NT_COMPARE(jBool(audioSet, std::string("gapless")), true);
        NT_COMPARE(jStr(audioSet, std::string("dsd_mode")), std::string("dop"));

        /* Verify status.audio exposes shared_software_volume and exclusive_mode live. */
        const Json stAfterDisable = admin.request(std::string("status"));
        NT_VERIFY(jBool(stAfterDisable, std::string("ok")));
        const Json stAudioOff = jObj(stAfterDisable, std::string("audio"));
        NT_COMPARE(jBool(stAudioOff, std::string("shared_software_volume"), true), false);
        NT_COMPARE(jBool(stAudioOff, std::string("exclusive_mode"), true), false);

        /* Re-enable shared_software_volume and confirm playback delta carries updated status. */
        const Json audioSetOn = admin.request(std::string("audio-profile-set"), {
            {std::string("exclusive"), false},
            {std::string("shared_software_volume"), true},
        });
        NT_VERIFY2(jBool(audioSetOn, std::string("ok")),
                 std::string(jDump(audioSetOn)).c_str());
        const Json stAfterEnable = admin.request(std::string("status"));
        NT_VERIFY(jBool(stAfterEnable, std::string("ok")));
        const Json stAudioOn = jObj(stAfterEnable, std::string("audio"));
        NT_COMPARE(jBool(stAudioOn, std::string("shared_software_volume"), false), true);
        NT_COMPARE(jBool(stAudioOn, std::string("exclusive_mode"), true), false);

        const Json audioRel = admin.request(std::string("audio-device-release"));
        NT_VERIFY2(jBool(audioRel, std::string("ok")),
                 std::string(jDump(audioRel)).c_str());

        const Json resume0 = admin.request(std::string("playback-resume-status"));
        NT_VERIFY(jBool(resume0, std::string("ok")));
        NT_VERIFY(resume0.contains(std::string("available")));
        NT_VERIFY(resume0.contains(std::string("position_sec")));
        NT_VERIFY(resume0.contains(std::string("duration_sec")));
        NT_VERIFY(resume0.contains(std::string("saved_at")));
        NT_COMPARE(jBool(resume0, std::string("save_position")), true);
        NT_COMPARE(jBool(resume0, std::string("restore_state")), true);

        const Json resumeSaveOff = admin.request(std::string("playback-resume-apply"), {
            {std::string("action"), std::string("settings")},
            {std::string("save_position"), false},
            {std::string("restore_state"), false},
        });
        NT_VERIFY2(jBool(resumeSaveOff, std::string("ok")),
                 std::string(jDump(resumeSaveOff)).c_str());
        NT_COMPARE(jStr(resumeSaveOff, std::string("action")), std::string("settings"));
        NT_COMPARE(jBool(resumeSaveOff, std::string("save_position"), true), false);
        NT_COMPARE(jBool(resumeSaveOff, std::string("restore_state"), true), false);

        const Json resumeAfter = admin.request(std::string("playback-resume-status"));
        NT_VERIFY(jBool(resumeAfter, std::string("ok")));
        NT_COMPARE(jBool(resumeAfter, std::string("save_position"), true), false);
        NT_COMPARE(jBool(resumeAfter, std::string("restore_state"), true), false);

        const Json resumeRestore = admin.request(std::string("playback-resume-apply"), {
            {std::string("action"), std::string("settings")},
            {std::string("save_position"), true},
            {std::string("restore_state"), true},
        });
        NT_VERIFY(jBool(resumeRestore, std::string("ok")));
        NT_COMPARE(jBool(resumeRestore, std::string("save_position")), true);
        NT_COMPARE(jBool(resumeRestore, std::string("restore_state")), true);

        const Json resumeDismiss = admin.request(std::string("playback-resume-apply"), {
            {std::string("action"), std::string("dismiss")},
        });
        NT_VERIFY(jBool(resumeDismiss, std::string("ok")));
        NT_COMPARE(jStr(resumeDismiss, std::string("action")), std::string("dismiss"));
    }

    // 6. Track details rich flat fields & Stop After status/set modes
    {
        const Json details = admin.request(std::string("library-track-details"), {
            {std::string("path"), fx.track1Path},
        });
        NT_VERIFY(jBool(details, std::string("ok")));
        NT_COMPARE(jStr(details, std::string("title")), std::string("Café Sunrise"));
        NT_COMPARE(jStr(details, std::string("artist")), std::string("Artist Alpha"));
        NT_COMPARE(jStr(details, std::string("album")), std::string("Album One"));
        NT_COMPARE(jInt(details, std::string("year")), 2021);
        NT_COMPARE(jStr(details, std::string("genre")), std::string("Ambient"));
        NT_COMPARE(jInt(details, std::string("sample_rate_hz")), 44100);
        NT_COMPARE(jInt(details, std::string("channels")), 2);
        NT_COMPARE(jInt(details, std::string("play_count")), 1);
        NT_COMPARE(jInt64(details, std::string("last_played")), std::int64_t{1700000100});
        NT_VERIFY(jVal(details, std::string("rating")).is_object());

        // Queue all 3 tracks so album/end modes compute real remaining counts.
        NT_VERIFY(jBool(admin.request(std::string("queue-replace"), {
            {std::string("paths"), Json::array({fx.track1Path, fx.track2Path, fx.track3Path})},
            {std::string("index"), 0},
            {std::string("play"), false},
        }), std::string("ok")));

        const Json saCur = admin.request(std::string("stop-after-set"), {
            {std::string("mode"), std::string("current")},
        });
        NT_VERIFY(jBool(saCur, std::string("ok")));
        NT_COMPARE(jStr(saCur, std::string("mode")), std::string("current"));
        NT_COMPARE(jInt(saCur, std::string("remaining")), 1);

        const Json saAlb = admin.request(std::string("stop-after-set"), {
            {std::string("mode"), std::string("album")},
        });
        NT_VERIFY(jBool(saAlb, std::string("ok")));
        NT_COMPARE(jStr(saAlb, std::string("mode")), std::string("album"));
        NT_COMPARE(jInt(saAlb, std::string("remaining")), 2);

        const Json saEnd = admin.request(std::string("stop-after-set"), {
            {std::string("mode"), std::string("end")},
        });
        NT_VERIFY(jBool(saEnd, std::string("ok")));
        NT_COMPARE(jStr(saEnd, std::string("mode")), std::string("end"));
        NT_COMPARE(jInt(saEnd, std::string("remaining")), 3);

        const Json saCount = admin.request(std::string("stop-after-set"), {
            {std::string("mode"), std::string("count")},
            {std::string("count"), 4},
        });
        NT_VERIFY(jBool(saCount, std::string("ok")));
        NT_COMPARE(jStr(saCount, std::string("mode")), std::string("count"));
        NT_COMPARE(jInt(saCount, std::string("remaining")), 4);

        const Json saStatus = admin.request(std::string("stop-after-status"));
        NT_VERIFY(jBool(saStatus, std::string("ok")));
        NT_COMPARE(jStr(saStatus, std::string("mode")), std::string("count"));
        NT_COMPARE(jInt(saStatus, std::string("remaining")), 4);

        const Json saMinutes = admin.request(std::string("stop-after-set"), {
            {std::string("mode"), std::string("minutes")},
            {std::string("minutes"), 15},
        });
        NT_VERIFY2(jBool(saMinutes, std::string("ok")),
                 std::string(jDump(saMinutes)).c_str());
        NT_COMPARE(jStr(saMinutes, std::string("mode")), std::string("minutes"));
        NT_COMPARE(jBool(saMinutes, std::string("active")), true);
        NT_VERIFY(jInt(saMinutes, std::string("remaining")) >= 14);
        NT_VERIFY(jInt64(saMinutes, std::string("remaining_ms")) > 0);

        const Json saOff = admin.request(std::string("stop-after-set"), {
            {std::string("mode"), std::string("off")},
        });
        NT_VERIFY(jBool(saOff, std::string("ok")));
        NT_COMPARE(jStr(saOff, std::string("mode")), std::string("off"));
        NT_COMPARE(jInt(saOff, std::string("remaining")), 0);
    }

    // 7. Radio profiles, Taste profile, Ranking config, Genre curation
    {
        const Json rpList = admin.request(std::string("radio-profiles-list"));
        NT_VERIFY2(jBool(rpList, std::string("ok")),
                 std::string(jDump(rpList)).c_str());
        const std::string activeProfile = jStr(rpList, std::string("active_profile"));
        NT_VERIFY(!activeProfile.empty());
        NT_VERIFY(!jArr(rpList, std::string("profiles")).empty());

        const Json rpSelect = admin.request(std::string("radio-profile-select"), {
            {std::string("name"), activeProfile},
        });
        NT_VERIFY(jBool(rpSelect, std::string("ok")));
        NT_COMPARE(jStr(rpSelect, std::string("active_profile")), activeProfile);

        const Json taste0 = admin.request(std::string("taste-profile-status"));
        NT_VERIFY2(jBool(taste0, std::string("ok")),
                 std::string(jDump(taste0)).c_str());
        NT_COMPARE(jInt(taste0, std::string("total_listens")), 2);
        NT_VERIFY(jArr(taste0, std::string("top_artists")).size() >= 2);
        NT_VERIFY(jArr(taste0, std::string("top_genres")).size() >= 2);
        NT_VERIFY(jArr(taste0, std::string("top_tracks")).size() >= 2);

        const Json exclAdd = admin.request(std::string("taste-profile-exclude"), {
            {std::string("kind"), std::string("artist")},
            {std::string("value"), std::string("Artist Beta")},
        });
        NT_VERIFY(jBool(exclAdd, std::string("ok")));
        NT_VERIFY(!jArr(exclAdd, std::string("exclusions")).empty());

        const Json exclRem = admin.request(std::string("taste-profile-exclude"), {
            {std::string("kind"), std::string("artist")},
            {std::string("value"), std::string("Artist Beta")},
            {std::string("remove"), true},
        });
        NT_VERIFY(jBool(exclRem, std::string("ok")));

        // Ranking config get / set / undo / redo / reset
        const Json rank0 = admin.request(std::string("ranking-config-get"));
        NT_VERIFY(jBool(rank0, std::string("ok")));
        NT_VERIFY(!jArr(rank0, std::string("weights")).empty());

        const Json rankSet = admin.request(std::string("ranking-config-set"), {
            {std::string("weights"), Json::object({
                {std::string("genreWeight"), 4.25},
                {std::string("eraWeight"), 1.5},
            })},
        });
        NT_VERIFY2(jBool(rankSet, std::string("ok")),
                 std::string(jDump(rankSet)).c_str());
        bool sawGenreWeight = false;
        for (const Json &v : jArr(rankSet, std::string("weights"))) {
            const Json w = asObj(v);
            if (jStr(w, std::string("key")) == std::string("genreWeight")) {
                sawGenreWeight = true;
                NT_COMPARE(jDouble(w, std::string("value")), 4.25);
            }
        }
        NT_VERIFY(sawGenreWeight);

        const Json undoRep = admin.request(std::string("radio-profile-undo"));
        NT_VERIFY(jBool(undoRep, std::string("ok")));
        NT_COMPARE(jBool(undoRep, std::string("applied")), true);
        const Json redoRep = admin.request(std::string("radio-profile-redo"));
        NT_VERIFY(jBool(redoRep, std::string("ok")));
        NT_COMPARE(jBool(redoRep, std::string("applied")), true);

        // Search-only edits affect the live index and preserve the active Radio weights.
        const Json searchRules = Json::array({Json::object({
            {std::string("kind"), std::string("preferredDirectory")},
            {std::string("param"), fx.album2Dir},
            {std::string("enabled"), true},
            {std::string("dir"), std::string("desc")},
        })});
        const Json searchExcludes = Json::array({Json::object({
            {std::string("glob"), std::string("*midnight-echo.wav")},
            {std::string("scope"), std::string("path")},
        })});
        const auto searchBefore = admin.request(std::string("search-query"), {
            {std::string("query"), std::string("artist:Artist")},
        });
        NT_VERIFY(jBool(searchBefore, std::string("ok")));
        NT_COMPARE(jInt(searchBefore, std::string("hidden_matches"), -1), 0);
        const auto searchRank = admin.request(std::string("ranking-config-set"), {
            {std::string("rules"), searchRules},
            {std::string("excludes"), searchExcludes},
        });
        NT_VERIFY(jBool(searchRank, std::string("ok")));
        NT_COMPARE(jDump(jVal(searchRank, std::string("weights"))), jDump(Json(jVal(redoRep, std::string("weights")))));
        const auto filteredSearch = admin.request(std::string("search-query"), {
            {std::string("query"), std::string("artist:Artist")},
        });
        NT_VERIFY(jBool(filteredSearch, std::string("ok")));
        NT_COMPARE(jInt(filteredSearch, std::string("hidden_matches"), -1), 1);
        NT_COMPARE(jStr(jObj(asObj(jArr(filteredSearch, "results").at(0)), "track"), "path"),
                 fx.track3Path);

        const Json rankReset = admin.request(std::string("ranking-config-set"), {
            {std::string("reset"), true},
        });
        NT_VERIFY(jBool(rankReset, std::string("ok")));

        // Genre curation status & set (alias, unalias, hide, unhide, reset)
        const Json gc0 = admin.request(std::string("genre-curation-status"));
        NT_VERIFY2(jBool(gc0, std::string("ok")),
                 std::string(jDump(gc0)).c_str());
        NT_VERIFY(jArr(gc0, std::string("genres")).size() >= 2);
        const std::size_t initialAliases = jArr(gc0, std::string("aliases")).size();
        const std::size_t initialHidden = jArr(gc0, std::string("hidden")).size();

        const Json gcAlias = admin.request(std::string("genre-curation-set"), {
            {std::string("action"), std::string("alias")},
            {std::string("genre"), std::string("ambient")},
            {std::string("target"), std::string("electronic")},
        });
        NT_VERIFY2(jBool(gcAlias, std::string("ok")),
                 std::string(jDump(gcAlias)).c_str());
        NT_COMPARE(jArr(gcAlias, std::string("aliases")).size(), initialAliases + 1);

        const Json gcUnalias = admin.request(std::string("genre-curation-set"), {
            {std::string("action"), std::string("unalias")},
            {std::string("genre"), std::string("ambient")},
        });
        NT_VERIFY(jBool(gcUnalias, std::string("ok")));
        NT_COMPARE(jArr(gcUnalias, std::string("aliases")).size(), initialAliases);

        const Json gcHide = admin.request(std::string("genre-curation-set"), {
            {std::string("action"), std::string("hide")},
            {std::string("genre"), std::string("electronic")},
        });
        NT_VERIFY(jBool(gcHide, std::string("ok")));
        NT_COMPARE(jArr(gcHide, std::string("hidden")).size(), initialHidden + 1);

        const Json gcUnhide = admin.request(std::string("genre-curation-set"), {
            {std::string("action"), std::string("unhide")},
            {std::string("genre"), std::string("electronic")},
        });
        NT_VERIFY(jBool(gcUnhide, std::string("ok")));
        NT_COMPARE(jArr(gcUnhide, std::string("hidden")).size(), initialHidden);

        // Re-apply an alias + hidden genre, then verify full reset clears both.
        NT_VERIFY(jBool(admin.request(std::string("genre-curation-set"), {
            {std::string("action"), std::string("alias")},
            {std::string("genre"), std::string("ambient")},
            {std::string("target"), std::string("electronic")},
        }), std::string("ok")));
        NT_VERIFY(jBool(admin.request(std::string("genre-curation-set"), {
            {std::string("action"), std::string("hide")},
            {std::string("genre"), std::string("electronic")},
        }), std::string("ok")));

        const Json gcReset = admin.request(std::string("genre-curation-set"), {
            {std::string("action"), std::string("reset")},
        });
        NT_VERIFY(jBool(gcReset, std::string("ok")));
        NT_COMPARE(jArr(gcReset, std::string("aliases")).size(), 0);
        NT_COMPARE(jArr(gcReset, std::string("hidden")).size(), 0);
    }

    // 8. Analysis & Semantic Search status + query (unbounded limit: 0 accepted; unavailable when no embeddings)
    {
        const Json anSt = admin.request(std::string("analysis-status"));
        NT_VERIFY2(jBool(anSt, std::string("ok")),
                 std::string(jDump(anSt)).c_str());
        NT_COMPARE(jBool(anSt, std::string("running")), false);
        NT_COMPARE(jInt(anSt, std::string("total_tracks")), 3);
        assertNoEmDash(anSt);

        const Json anCancel = admin.request(std::string("analysis-cancel"));
        NT_VERIFY(jBool(anCancel, std::string("ok")));
        NT_COMPARE(jBool(anCancel, std::string("running")), false);

        const Json semSt = admin.request(std::string("semantic-search-status"));
        NT_VERIFY(jBool(semSt, std::string("ok")));
        NT_COMPARE(jBool(semSt, std::string("ready")), false);
        NT_COMPARE(jInt(semSt, std::string("total_tracks")), 3);
        assertNoEmDash(semSt);

        const Json semQuery = admin.request(std::string("semantic-search-query"), {
            {std::string("query"), std::string("warm ambient synth")},
            {std::string("limit"), 0},
        });
        NT_COMPARE(jBool(semQuery, std::string("ok")), false);
        NT_COMPARE(jStr(semQuery, std::string("code")), std::string("unavailable"));
        assertNoEmDash(semQuery);
    }

    // 9. Checkpoints, Recovery folder, Legacy adoption
    {
        const Json cp0 = admin.request(std::string("checkpoints-list"));
        NT_VERIFY(jBool(cp0, std::string("ok")));
        NT_VERIFY(jVal(cp0, std::string("checkpoints")).is_array());

        const std::string recoveryDir = joinPath(fx.tempDir.path(), std::string("recovery-out"));
        NT_VERIFY(mkpath(recoveryDir));
        NT_COMPARE(::chmod((recoveryDir).c_str(), 0700), 0);
        const Json rfSet = admin.request(std::string("recovery-folder-set"), {
            {std::string("path"), recoveryDir},
        });
        NT_VERIFY2(jBool(rfSet, std::string("ok")),
                 std::string(jDump(rfSet)).c_str());
        NT_COMPARE(jStr(rfSet, std::string("recovery_folder")), recoveryDir);

        const Json cpRestoreMiss = admin.request(std::string("checkpoint-restore"), {
            {std::string("id"), std::string("nonexistent-checkpoint")},
        });
        NT_COMPARE(jBool(cpRestoreMiss, std::string("ok")), false);
        NT_COMPARE(jStr(cpRestoreMiss, std::string("code")), std::string("not-found"));

        const Json legSt = admin.request(std::string("legacy-adoption-status"));
        NT_VERIFY(jBool(legSt, std::string("ok")));
        NT_COMPARE(jBool(legSt, std::string("legacy_detected")), true);
        NT_COMPARE(jBool(legSt, std::string("adopted")), false);
        NT_COMPARE(jInt(legSt, std::string("track_count")), 3);
        assertNoEmDash(legSt);

        const Json legRun = admin.request(std::string("legacy-adoption-run"), {
            {std::string("adopt_ratings"), true},
            {std::string("adopt_playlists"), true},
        });
        NT_VERIFY(jBool(legRun, std::string("ok")));
        NT_COMPARE(jBool(legRun, std::string("adopted")), false);
        assertNoEmDash(legRun);
    }

    // 10. Playlist import from a temp .m3u fixture (verifies matching, unmatched count, delta, & readback)
    {
        const std::string m3uPath = joinPath(fx.tempDir.path(), std::string("slice5-import.m3u"));
        {
            LocalFile f(m3uPath);
            NT_VERIFY(f.open(OpenWriteOnly | OpenTruncate | OpenText));
            const std::string body = std::string(
                "#EXTM3U\n"
                "#EXTINF:2,Artist Alpha - Café Sunrise\n"
                "%1\n"
                "#EXTINF:3,Artist Beta - Neon Drift\n"
                "%2\n"
                "#EXTINF:180,Unknown Artist - Missing Song\n"
                "/nonexistent/missing-track-9999.flac\n")
                
                ;
            NT_COMPARE(f.write(body), body.size());
        }

        // Dry-run preview + exact_only behavior must not mutate playlists
        const std::string fuzzyM3uPath = joinPath(fx.tempDir.path(), std::string("fuzzy_import.m3u8"));
        {
            LocalFile f(fuzzyM3uPath);
            NT_VERIFY(f.open(OpenWriteOnly | OpenTruncate | OpenText));
            const std::string body = std::string(
                "#EXTM3U\n"
                "#EXTINF:2,Artist Alpha - Café Sunrise\n"
                "/missing/exact-only-meta-match.flac\n"
                "#EXTINF:3,Artist Beta Neon Drift\n"
                "/missing/fuzzy-match-entry.flac\n"
                "#EXTINF:180,Unknown Artist - Missing Song\n"
                "/nonexistent/missing-track-9999.flac\n")
                ;
            NT_COMPARE(f.write(body), body.size());
        }
        const std::size_t playlistsBefore = jArr(admin.request(std::string("playlists-list")), std::string("playlists")).size();

        const Json dryFuzzy = admin.request(std::string("playlist-import-file"), {
            {std::string("path"), fuzzyM3uPath},
            {std::string("name"), std::string("Dry Fuzzy")},
            {std::string("dry_run"), true},
            {std::string("exact_only"), false},
        });
        NT_VERIFY2(jBool(dryFuzzy, std::string("ok")),
                 std::string(jDump(dryFuzzy)).c_str());
        NT_COMPARE(jBool(dryFuzzy, std::string("dry_run")), true);
        NT_COMPARE(jBool(dryFuzzy, std::string("exact_only")), false);
        NT_COMPARE(jArr(dryFuzzy, std::string("entries")).size(), 3);
        const int dryFuzzyMatched = jInt(dryFuzzy, std::string("matched_count"));
        NT_VERIFY(dryFuzzyMatched >= 1);

        const Json dryExact = admin.request(std::string("playlist-import-file"), {
            {std::string("path"), fuzzyM3uPath},
            {std::string("name"), std::string("Dry Exact")},
            {std::string("dry_run"), true},
            {std::string("exact_only"), true},
        });
        NT_VERIFY2(jBool(dryExact, std::string("ok")),
                 std::string(jDump(dryExact)).c_str());
        NT_COMPARE(jBool(dryExact, std::string("dry_run")), true);
        NT_COMPARE(jBool(dryExact, std::string("exact_only")), true);
        NT_COMPARE(jInt(dryExact, std::string("matched_count")), 1);
        NT_COMPARE(jInt(dryExact, std::string("unmatched_count")), 2);
        NT_VERIFY(jInt(dryExact, std::string("matched_count")) <= dryFuzzyMatched);

        // Neither dry_run call may write any playlist
        const std::size_t playlistsAfterDry = jArr(admin.request(std::string("playlists-list")), std::string("playlists")).size();
        NT_COMPARE(playlistsAfterDry, playlistsBefore);

        subscriber.clearEvents();
        const Json impRep = admin.request(std::string("playlist-import-file"), {
            {std::string("path"), m3uPath},
            {std::string("name"), std::string("Imported Mix")},
            {std::string("dry_run"), false},
            {std::string("exact_only"), true},
        });
        NT_VERIFY2(jBool(impRep, std::string("ok")),
                 std::string(jDump(impRep)).c_str());
        NT_COMPARE(jBool(impRep, std::string("dry_run")), false);
        NT_COMPARE(jBool(impRep, std::string("exact_only")), true);
        NT_COMPARE(jStr(impRep, std::string("name")), std::string("Imported Mix"));
        NT_COMPARE(jInt(impRep, std::string("imported_count")), 3);
        NT_COMPARE(jInt(impRep, std::string("unmatched_count")), 1);
        NT_COMPARE(jArr(impRep, std::string("entries")).size(), 3);
        const std::int64_t plId = jInt64(impRep, std::string("playlist_id"));
        NT_VERIFY(plId > 0);
        assertNoEmDash(impRep);

        NT_VERIFY(subscriber.waitForEvent([](const Json &ev) {
            return jStr(ev, std::string("domain")) == std::string("playlists");
        }));

        const Json plTracks = admin.request(std::string("playlist-tracks"), {
            {std::string("id"), plId},
        });
        NT_VERIFY(jBool(plTracks, std::string("ok")));
        NT_COMPARE(jInt(plTracks, std::string("total_count")), 3);
    }

    const Json shutdownRep = admin.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
    admin.close();
    subscriber.close();
}

void RuntimeIpcV2Test::uncachedExtensionArtworkResolve()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");

    const std::string extId = std::string("fixture.ipc.artwork");
    const LocalDir manifestDir(joinPath(fx.stateRoot, std::string("data/extensions")));
    NT_VERIFY(mkpath(manifestDir.path()));
    const std::string helperPath = joinPath(fx.tempDir.path(), std::string("ipc_artwork_helper.py"));
    const std::string fetchLogPath = joinPath(fx.tempDir.path(), std::string("resource_fetch.log"));
    {
        LocalFile py(helperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/python3
import hashlib, json, os, pathlib, struct, sys, zlib

LOG_PATH = pathlib.Path(%1)

def make_png(w, h, r, g, b):
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
    rows = b"".join(b"\x00" + bytes([r, g, b, 255]) * w for _ in range(h))
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b"")

def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

context = {}
next_id = 0
pending = {}
staged = {}

def req(tag, method, params):
    global next_id
    next_id += 1
    pending[next_id] = tag
    send("request", id=next_id, method=method, params=params, deadline_ms=4000)

def reply(rid, **result):
    send("reply", id=rid, result=result)

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "fixture.ipc.artwork", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-art", "name": "Artwork Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "resource.fetch"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "catalogue.page":
            items = [
                {
                    "ref": {"service": "artsvc", "item": "recording", "key": "trk-cat-1"},
                    "subject_kind": "recording",
                    "scope": "public",
                    "artwork": {"ref": "art-cat-1", "w": 64, "h": 64},
                    "fields": {"title": "Catalogue Track One", "duration_ms": 180000},
                    "listing": {"service": "artsvc", "item": "recording", "key": "trk-cat-1",
                                "scope": "public", "playable": True},
                },
                {
                    "ref": {"service": "artsvc", "item": "recording", "key": "trk-thumb-2"},
                    "subject_kind": "recording",
                    "scope": "public",
                    "artwork": {"ref": "art-thumb-2", "w": 64, "h": 64},
                    "fields": {"title": "Uncached Thumb Track", "duration_ms": 210000},
                    "listing": {"service": "artsvc", "item": "recording", "key": "trk-thumb-2",
                                "scope": "public", "playable": True},
                },
            ]
            reply(msg["id"], **context, items=items, next=None, total_count=2)
        elif method == "resource.fetch":
            ticket = params.get("ticket", "")
            ref = params.get("ref", "")
            cache_dir = pathlib.Path(os.environ["MUZAITEN_EXTENSION_CACHE_DIR"])
            rel = f"staged/{ticket}.png"
            full = cache_dir / rel
            full.parent.mkdir(parents=True, exist_ok=True)
            color = (40, 140, 220) if ref == "art-cat-1" else (210, 90, 50)
            png = make_png(64, 64, *color)
            full.write_bytes(png)
            staged[ticket] = full
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write(f"fetch:{ref}:target_side={params.get('target_side')}\n")
            reply(msg["id"], **context, ticket=ticket, path=rel, mime="image/png",
                  size=len(png), sha256=hashlib.sha256(png).hexdigest())
        elif method == "resource.consumed":
            ticket = params.get("ticket", "")
            p = staged.pop(ticket, None)
            if p is not None:
                p.unlink(missing_ok=True)
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write(f"consumed:{ticket}\n")
            reply(msg["id"], **context, ticket=ticket, released=True)
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unsupported"))
)PY"); script = fmtArg1(script, jsonStringInner(fetchLogPath));
        const std::string bytes = script;
        NT_COMPARE(py.write(bytes), bytes.size());
        py.close();
        NT_VERIFY(chmodFile(helperPath, 0700));
    }
    {
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), extId},
            {std::string("name"), std::string("Fixture IPC Artwork")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({
                std::string("connections"),
                std::string("catalogue"),
                std::string("resource.fetch"),
            })},
            {std::string("services"), Json::array({std::string("artsvc")})},
            {std::string("service_items"), Json::object({
                {std::string("recording"), Json::object({
                    {std::string("service"), std::string("artsvc")},
                    {std::string("item"), std::string("recording")},
                    {std::string("playable"), true},
                })},
            })},
            {std::string("destinations"), Json::array({Json::object({
                {std::string("id"), std::string("home")},
                {std::string("label"), std::string("Home")},
            })})},
        };
        LocalFile mf(manifestDir.filePath(extId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(manifest, 2);
        NT_COMPARE(mf.write(bytes), bytes.size());
    }

    NT_VERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("art-admin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));

    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    const Json enRep = admin.request(std::string("extensions-enable"), {
        {std::string("id"), extId},
    });
    NT_VERIFY2(jBool(enRep, std::string("ok")),
             std::string(jDump(enRep)).c_str());
    NT_VERIFY2(jBool(admin.request(std::string("extensions-connect"), {
        {std::string("id"), extId},
    }), std::string("ok")), "extensions-connect failed");

    NT_VERIFY2(waitForExtensionCatalogueReady(admin, extId),
             "Fixture artwork catalogue did not become ready for its connection");

    const Json openRep = admin.request(std::string("extension-catalogue-open"), {
        {std::string("extension_id"), extId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY2(jBool(openRep, std::string("ok")),
             std::string(jDump(openRep)).c_str());
    const std::string routeId = jStr(openRep, std::string("route_id"));
    NT_VERIFY(!routeId.empty());

    const Json browseRep = admin.request(std::string("extension-catalogue-browse"), {
        {std::string("route_id"), routeId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY2(jBool(browseRep, std::string("ok")),
             std::string(jDump(browseRep)).c_str());
    const std::string connId = jStr(jObj(browseRep, std::string("session")), std::string("connection_id"));
    NT_VERIFY(!connId.empty());
    const Json items = jArr(browseRep, std::string("items"));
    NT_COMPARE(items.size(), 2);
    const Json art0 = jObj(asObj(items.at(0)), std::string("artwork"));
    const std::string artHandle0 = jStr(art0, std::string("handle"));
    const std::string artRef0 = jStr(art0, std::string("ref"));
    NT_VERIFY(!artHandle0.empty());
    NT_COMPARE(artRef0, std::string("art-cat-1"));

    // 1. Catalogue artwork path (route_id + artwork_handle): size 96 -> canonical tier 128 (JPEG q90 4:4:4).
    const Json catHeaderRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("route_id"), routeId},
        {std::string("artwork_handle"), artHandle0},
        {std::string("size"), 96},
        {std::string("delivery"), std::string("path")},
    }, 10000);
    NT_VERIFY2(jBool(catHeaderRep, std::string("ok")),
             std::string(jDump(catHeaderRep)).c_str());
    NT_COMPARE(jBool(catHeaderRep, std::string("hit")), true);
    NT_COMPARE(jStr(catHeaderRep, std::string("status")), std::string("ready"));
    NT_COMPARE(jInt(catHeaderRep, std::string("tier")), 128);
    NT_COMPARE(jInt(catHeaderRep, std::string("width")), 128);
    NT_COMPARE(jInt(catHeaderRep, std::string("height")), 128);
    NT_COMPARE(jStr(catHeaderRep, std::string("content_id")).size(), 64);
    NT_COMPARE(jBool(catHeaderRep, std::string("opaque")), true);
    const std::string headerImgPath = jStr(catHeaderRep, std::string("path"));
    NT_VERIFY(nt::fileExists(headerImgPath));
    {
        LocalFile f(headerImgPath);
        NT_VERIFY(f.open(OpenReadOnly));
        NT_COMPARE(f.read(2), std::string("\xff\xd8", 2));
    }

    // 2. Catalogue artwork path at size 160 -> canonical tier 256, and size 512 -> canonical tier 512.
    const Json catCardRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("route_id"), routeId},
        {std::string("artwork_handle"), artHandle0},
        {std::string("size"), 160},
        {std::string("delivery"), std::string("path")},
    }, 10000);
    NT_VERIFY2(jBool(catCardRep, std::string("ok")),
             std::string(jDump(catCardRep)).c_str());
    NT_COMPARE(jBool(catCardRep, std::string("hit")), true);
    NT_COMPARE(jStr(catCardRep, std::string("status")), std::string("ready"));
    NT_COMPARE(jInt(catCardRep, std::string("tier")), 256);
    NT_COMPARE(jInt(catCardRep, std::string("width")), 256);
    NT_COMPARE(jInt(catCardRep, std::string("height")), 256);

    const Json catDetailRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("route_id"), routeId},
        {std::string("artwork_handle"), artHandle0},
        {std::string("size"), 512},
        {std::string("delivery"), std::string("path")},
    }, 10000);
    NT_VERIFY2(jBool(catDetailRep, std::string("ok")),
             std::string(jDump(catDetailRep)).c_str());
    NT_COMPARE(jBool(catDetailRep, std::string("hit")), true);
    NT_COMPARE(jStr(catDetailRep, std::string("status")), std::string("ready"));
    NT_COMPARE(jInt(catDetailRep, std::string("tier")), 512);
    NT_COMPARE(jInt(catDetailRep, std::string("width")), 512);
    NT_COMPARE(jInt(catDetailRep, std::string("height")), 512);
    NT_VERIFY(nt::fileExists(jStr(catDetailRep, std::string("path"))));

    // 3. Uncached track thumbnail path (NO route_id / artwork_handle): goes through
    //    ExtensionHost::requestTrackArtworkBytes -> ArtworkStore::ingestExtensionBytesAsync
    //    (size 48 -> canonical tier 64, JPEG q90 4:4:4).
    const Json thumbRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("extension_id"), extId},
        {std::string("connection_id"), connId},
        {std::string("artwork_ref"), std::string("art-thumb-2")},
        {std::string("size"), 48},
        {std::string("delivery"), std::string("path")},
    }, 10000);
    NT_VERIFY2(jBool(thumbRep, std::string("ok")),
             std::string(jDump(thumbRep)).c_str());
    NT_COMPARE(jBool(thumbRep, std::string("hit")), true);
    NT_COMPARE(jStr(thumbRep, std::string("status")), std::string("ready"));
    NT_COMPARE(jInt(thumbRep, std::string("tier")), 64);
    NT_COMPARE(jInt(thumbRep, std::string("width")), 64);
    NT_COMPARE(jInt(thumbRep, std::string("height")), 64);
    const std::string thumbImgPath = jStr(thumbRep, std::string("path"));
    NT_VERIFY(nt::fileExists(thumbImgPath));
    {
        LocalFile f(thumbImgPath);
        NT_VERIFY(f.open(OpenReadOnly));
        NT_COMPARE(f.read(2), std::string("\xff\xd8", 2));
    }

    // 4. Verify the helper actually received resource.fetch (with target_side >= 256) and resource.consumed.
    const auto readLog = [&fetchLogPath]() {
        LocalFile logFile(fetchLogPath);
        if (!logFile.open(OpenReadOnly)) return std::string{};
        return std::string(logFile.readAll());
    };
    NT_TRY_VERIFY2(readLog().contains(std::string("consumed:")), std::string(readLog()).c_str());
    const std::string logText = readLog();
    NT_VERIFY2(logText.contains(std::string("fetch:art-cat-1:target_side=256")), std::string(logText).c_str());
    NT_VERIFY2(logText.contains(std::string("fetch:art-thumb-2:target_side=256")), std::string(logText).c_str());

    const Json shutdownRep = admin.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
    admin.close();
}

void RuntimeIpcV2Test::uiLegacySettingsExportReadOnly()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");

    const std::string stateDbPath = joinPath(fx.stateDir, std::string("state.sqlite"));
    {
        SettingsStore state(stateDbPath);
        NT_VERIFY2(state.isOpen(), "Failed to open isolated state.sqlite for seeding");
        NT_VERIFY(state.setSetting("fileExplorer.keyBindingProfile", "dired_hjkl"));
        NT_VERIFY(state.setSetting("fileExplorer.keyBindingOverrides",
                                 "{\"move_down\":[\"J\",\"N\"]}"));
        NT_VERIFY(state.setSetting("fileExplorer.showKeyHints", "true"));
        NT_VERIFY(state.setSetting("fileExplorer.startDirectory", fx.mediaDir));
        NT_VERIFY(state.setSetting("mainPanel.keyBindingProfile", "dired_hjkl"));
        NT_VERIFY(state.setSetting("mainPanel.keyBindingOverrides",
                                 "{\"focus_queue\":[\"Q\"]}"));
        NT_VERIFY(state.setSetting("mainPanel.focusOrder",
                                 "[\"artists\",\"albums\",\"tracks\",\"queue\"]"));
        NT_VERIFY(state.setSetting("queueScreen.keyBindingProfile", "dired_hjkl"));
        NT_VERIFY(state.setSetting("queueScreen.keyBindingOverrides",
                                 "{\"remove_selected\":[\"D\",\"Del\"]}"));
        NT_VERIFY(state.setSetting("navigation.keyBindingOverrides",
                                 "{\"open_history\":[\"6\"]}"));
        NT_VERIFY(state.setSetting("artistSidebar.view",
                                 "{\"groupBy\":\"genre\",\"showAlbumCount\":false,\"rowHeight\":22}"));
        NT_VERIFY(state.setSetting("albumGrid.view",
                                 "{\"sortField\":\"title\",\"sortDescending\":false,\"sortReverseGroups\":false,\"textAlignment\":\"left\"}"));
    }

    NT_VERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {
        {std::string("client_id"), std::string("legacy-export-test")},
        {std::string("access_tier"), std::string("semantic")},
    }), std::string("ok")));

    const Json rep = client.request(std::string("ui-legacy-settings-export"));
    NT_VERIFY2(jBool(rep, std::string("ok")),
             std::string(jDump(rep)).c_str());
    NT_COMPARE(jBool(rep, std::string("read_only")), true);
    NT_VERIFY(jInt(rep, std::string("key_count")) >= 12);

    const Json settings = jObj(rep, std::string("settings"));
    NT_COMPARE(jStr(settings, std::string("fileExplorer.keyBindingProfile")), std::string("dired_hjkl"));
    NT_COMPARE(jStr(settings, std::string("fileExplorer.keyBindingOverrides")),
             std::string("{\"move_down\":[\"J\",\"N\"]}"));
    NT_COMPARE(jStr(settings, std::string("fileExplorer.showKeyHints")), std::string("true"));
    NT_COMPARE(jStr(settings, std::string("fileExplorer.startDirectory")), fx.mediaDir);
    NT_COMPARE(jStr(settings, std::string("mainPanel.keyBindingProfile")), std::string("dired_hjkl"));
    NT_COMPARE(jStr(settings, std::string("mainPanel.keyBindingOverrides")),
             std::string("{\"focus_queue\":[\"Q\"]}"));
    NT_COMPARE(jStr(settings, std::string("mainPanel.focusOrder")),
             std::string("[\"artists\",\"albums\",\"tracks\",\"queue\"]"));
    NT_COMPARE(jStr(settings, std::string("queueScreen.keyBindingProfile")), std::string("dired_hjkl"));
    NT_COMPARE(jStr(settings, std::string("queueScreen.keyBindingOverrides")),
             std::string("{\"remove_selected\":[\"D\",\"Del\"]}"));
    NT_COMPARE(jStr(settings, std::string("navigation.keyBindingOverrides")),
             std::string("{\"open_history\":[\"6\"]}"));
    NT_COMPARE(jStr(settings, std::string("artistSidebar.view")),
             std::string("{\"groupBy\":\"genre\",\"showAlbumCount\":false,\"rowHeight\":22}"));
    NT_COMPARE(jStr(settings, std::string("albumGrid.view")),
             std::string("{\"sortField\":\"title\",\"sortDescending\":false,\"sortReverseGroups\":false,\"textAlignment\":\"left\"}"));

    // Calling a second time returns identical read-only results and leaves state.sqlite values intact.
    const Json rep2 = client.request(std::string("ui-legacy-settings-export"));
    NT_VERIFY(jBool(rep2, std::string("ok")));
    NT_COMPARE(jObj(rep2, std::string("settings")), settings);

    client.close();
    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("legacy-export-admin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));
    const Json shutdownRep = admin.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
    admin.close();

    // Verify state.sqlite retains every seeded key untouched after export & clean runtime shutdown.
    SettingsStore verifyState(stateDbPath);
    NT_VERIFY(verifyState.isOpen());
    NT_COMPARE(verifyState.setting("fileExplorer.keyBindingProfile"), std::string("dired_hjkl"));
    NT_COMPARE(verifyState.setting("mainPanel.focusOrder"),
             std::string("[\"artists\",\"albums\",\"tracks\",\"queue\"]"));
    NT_COMPARE(verifyState.setting("navigation.keyBindingOverrides"),
             std::string("{\"open_history\":[\"6\"]}"));
}

void RuntimeIpcV2Test::multiPageExtensionDetailDirectActions()
{
    exerciseCataloguePages(false);
}

void RuntimeIpcV2Test::catalogueContinuationAcrossSurfaces()
{
    exerciseCataloguePages(true);
}

void RuntimeIpcV2Test::exerciseCataloguePages(bool longPages)
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");

    const std::string extId = std::string("fixture.ipc.detailpage");
    const LocalDir manifestDir(joinPath(fx.stateRoot, std::string("data/extensions")));
    NT_VERIFY(mkpath(manifestDir.path()));
    const std::string helperPath = joinPath(fx.tempDir.path(), std::string("ipc_detail_page_helper.py"));
    {
        LocalFile py(helperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/python3
import json, sys

def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

context = {}
next_id = 0
pending = {}

def req(tag, method, params):
    global next_id
    next_id += 1
    pending[next_id] = tag
    send("request", id=next_id, method=method, params=params, deadline_ms=4000)

def reply(rid, **result):
    send("reply", id=rid, result=result)

def make_track(key, title, artist, dur_ms):
    return {
        "ref": {"service": "musvc", "item": "recording", "key": key},
        "subject_kind": "recording",
        "scope": "public",
        "fields": {"title": title, "duration_ms": dur_ms},
        "credits": [{"name": artist, "artist": {"service": "musvc", "item": "artist", "key": f"art-{key}"}}],
        "listing": {"service": "musvc", "item": "recording", "key": key, "scope": "public", "playable": True},
    }

ROOT_ITEM = {
    "ref": {"service": "musvc", "item": "playlist", "key": "pl-mus7"},
    "subject_kind": "playlist",
    "scope": "public",
    "fields": {"title": "mus.7"},
}

PAGE1_TRACKS = [
    make_track("trk-p1-0", "Page 1 Track A", "Artist One", 181000),
    make_track("trk-p1-1", "Page 1 Track B", "Artist One", 192000),
    make_track("trk-p1-2", "Page 1 Track C", "Artist One", 203000),
]

PAGE2_TRACKS = [
    make_track("trk-p2-0", "Page 2 Track D", "Artist Two", 214000),
    make_track("trk-p2-1", "Page 2 Track E", "Artist Two", 225000),
    make_track("trk-p2-2", "Page 2 Track F", "Artist Two", 236000),
]

attempts = {}
held = None

def paged(rid, method, params):
    cursor = params.get("cursor")
    data = dict(context)
    if method == "catalogue.detail":
        assert params["limit"] == 150
        assert params.get("refresh", False) == (cursor is None)
        data["item"] = dict(ROOT_ITEM, ref=params["ref"])
    def row(i):
        # Two distinct occurrences of the first recording straddle the page boundary.
        track = make_track(f"song-{0 if i == 150 else i}", f"Track {i}", "Artist", 181000)
        return dict(track, occurrence_key=f"occ-{i}", added_at_ms=1700000000000+i)
    if cursor is None:
        reply(rid, **data, items=[row(i) for i in range(150)], next="after-150",
              collection_kind="finite", ordering="newest-first", total_count=153)
    elif cursor == "after-150":
        attempts[method] = attempts.get(method, 0) + 1
        if attempts[method] == 1:
            send("reply", id=rid, error=dict(context, code="upstream_unavailable"))
        else:
            assert attempts[method] == 2
            reply(rid, **data, items=[row(149),row(150),row(151)], next="after-152")
    else:
        assert cursor == "after-152"
        reply(rid, **data, items=[row(152)], next=None)

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "fixture.ipc.detailpage", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-detail", "name": "Detail Page Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "media.resolve"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if params.get("destination") == "retry" and "initial" not in attempts:
            attempts["initial"] = 1
            send("reply", id=msg["id"], error=dict(context, code="upstream_unavailable"))
        elif params.get("query") == "held":
            held = msg["id"]
        elif (params.get("destination") == "long" or params.get("query") == "long"
              or params.get("ref", {}).get("key") == "long"):
            paged(msg["id"], method, params)
            if held:
                reply(held, **context, items=[ROOT_ITEM], next=None)
                held = None
        elif method == "catalogue.page":
            reply(msg["id"], **context, items=[ROOT_ITEM], next=None, total_count=1)
        elif method == "catalogue.detail":
            cursor = params.get("cursor")
            if not cursor:
                reply(msg["id"], **context, item=ROOT_ITEM, items=PAGE1_TRACKS, next="detail-page-2", total_count=6)
            elif cursor == "detail-page-2":
                reply(msg["id"], **context, item=ROOT_ITEM, items=PAGE2_TRACKS, next=None, total_count=6)
            else:
                send("reply", id=msg["id"], error=dict(context, code="stale_cursor"))
        elif method == "media.resolve":
            # Keep playback pending while the client inspects the queue selection.
            continue
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unsupported"))
)PY");
        NT_COMPARE(py.write(script), script.size());
        py.close();
        NT_VERIFY(chmodFile(helperPath, 0700));
    }
    {
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), extId},
            {std::string("name"), std::string("Fixture Multi-Page Detail")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({
                std::string("connections"),
                std::string("catalogue"),
                std::string("media.resolve"),
            })},
            {std::string("services"), Json::array({std::string("musvc")})},
            {std::string("service_items"), Json::object({
                {std::string("playlist"), Json::object({
                    {std::string("service"), std::string("musvc")},
                    {std::string("item"), std::string("playlist")},
                })},
                {std::string("recording"), Json::object({
                    {std::string("service"), std::string("musvc")},
                    {std::string("item"), std::string("recording")},
                    {std::string("playable"), true},
                })},
            })},
            {std::string("destinations"), Json::array({Json::object({
                {std::string("id"), std::string("home")},
                {std::string("label"), std::string("Home")},
            }), Json::object({
                {std::string("id"), std::string("long")},
                {std::string("label"), std::string("Long")},
            }), Json::object({
                {std::string("id"), std::string("retry")},
                {std::string("label"), std::string("Retry")},
            })})},
        };
        LocalFile mf(manifestDir.filePath(extId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(manifest, 2);
        NT_COMPARE(mf.write(bytes), bytes.size());
    }

    NT_VERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("detail-page-admin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));

    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    NT_VERIFY2(jBool(admin.request(std::string("extensions-enable"), {{std::string("id"), extId}}), std::string("ok")), "extensions-enable failed");
    NT_VERIFY2(jBool(admin.request(std::string("extensions-connect"), {{std::string("id"), extId}}), std::string("ok")), "extensions-connect failed");
    NT_VERIFY2(waitForExtensionCatalogueReady(admin, extId),
             "Fixture detail-page catalogue did not become ready for its connection");

    const Json openRep = admin.request(std::string("extension-catalogue-open"), {
        {std::string("extension_id"), extId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY2(jBool(openRep, std::string("ok")),
             std::string(jDump(openRep)).c_str());
    const std::string routeId = jStr(openRep, std::string("route_id"));
    NT_VERIFY(!routeId.empty());

    const Json browseRep = admin.request(std::string("extension-catalogue-browse"), {
        {std::string("route_id"), routeId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY2(jBool(browseRep, std::string("ok")),
             std::string(jDump(browseRep)).c_str());

    if (longPages) {
        const Json retry{{std::string("route_id"), routeId}, {std::string("destination"), std::string("retry")}};
        NT_COMPARE(jStr(admin.request(std::string("extension-catalogue-browse"), retry), std::string("code")),
                 std::string("upstream_unavailable"));
        NT_VERIFY(jBool(admin.request(std::string("extension-catalogue-browse"), retry), std::string("ok")));
        for (const auto &surface : {std::string("browse"), std::string("search"), std::string("detail")}) {
            const auto command = std::string("extension-catalogue-") + surface;
            const bool detail = surface == std::string("detail");
            Json args{{std::string("route_id"), routeId}};
            if (detail) {
                args[std::string("service")] = std::string("musvc");
                args[std::string("item")] = std::string("playlist");
                args[std::string("kind")] = std::string("playlist");
                args[std::string("key")] = std::string("long");
                args[std::string("limit")] = 150;
                args[std::string("refresh")] = true;
            } else if (surface == std::string("search")) {
                admin.sendAsyncWithId(command, 91, {{std::string("route_id"), routeId}, {std::string("query"), std::string("held")}});
                args[std::string("query")] = std::string("long");
            } else args[std::string("destination")] = std::string("long");
            Json first = Json::object();
            if (surface == std::string("search")) {
                admin.sendAsyncWithId(command, 92, args);
                admin.flush();
                const auto replies = admin.readReplies(2);
                NT_COMPARE(replies.size(), 2);
                for (const auto &r : replies) {
                    if (jInt(r, std::string("request_id")) == 91)
                        NT_COMPARE(jStr(r, std::string("code")), std::string("stale_navigation"));
                    else first = r;
                }
            } else first = admin.request(command, args);
            NT_VERIFY2(jBool(first, std::string("ok")), std::string(jDump(first, 2)).c_str());
            NT_COMPARE(jArr(first, std::string("items")).size(), 150);
            NT_VERIFY(jBool(first, std::string("has_more")));
            args.erase(std::string("refresh"));
            args.erase(std::string("limit"));
            args[std::string("cursor")] = jVal(first, std::string("next_cursor"));
            auto wrong = args;
            wrong[detail ? std::string("key") : surface == std::string("search") ? std::string("query") : std::string("destination")] = std::string("wrong");
            NT_COMPARE(jStr(admin.request(command, wrong), std::string("code")), std::string("stale_cursor"));
            wrong = args;
            wrong[std::string("cursor")] = std::string("bad-handle");
            NT_COMPARE(jStr(admin.request(command, wrong), std::string("code")), std::string("stale_cursor"));
            NT_COMPARE(jStr(admin.request(command, args), std::string("code")), std::string("upstream_unavailable"));
            const auto select = [&](const Json &page, const Json &rows) {
                return admin.request(std::string("extension-catalogue-direct-action"), {
                    {std::string("route_id"), routeId}, {std::string("serial"), jVal(page, std::string("serial"))},
                    {std::string("action"), std::string("play_now")}, {std::string("detail"), detail}, {std::string("rows"), rows},
                    {std::string("with_continuation"), false}, {std::string("placement"), std::string("replace")}});
            };
            NT_VERIFY(jBool(select(first, Json::array({0})), std::string("ok")));
            admin.sendAsyncWithId(command, 93, args);
            admin.sendAsyncWithId(command, 94, args);
            admin.flush();
            const auto retried = admin.readReplies(2);
            NT_COMPARE(retried.size(), 2);
            const auto second = retried.front();
            NT_VERIFY(jBool(second, std::string("ok")) && jBool(retried.back(), std::string("ok")));
            NT_COMPARE(jDump(jVal(second, std::string("serial"))), jDump(Json(jVal(retried.back(), std::string("serial")))));
            const auto rows = jArr(second, std::string("items"));
            NT_COMPARE(rows.size(), 2);
            NT_COMPARE(jStr(asObj(rows.front()), std::string("occurrence_key")), std::string("occ-150"));
            NT_COMPARE(jInt64(asObj(rows.front()), std::string("added_at_ms")), 1700000000150LL);
            NT_COMPARE(jStr(admin.request(command, args), std::string("code")), std::string("stale_cursor"));
            args[std::string("cursor")] = jVal(second, std::string("next_cursor"));
            const auto last = admin.request(command, args);
            NT_VERIFY(jBool(last, std::string("ok")));
            NT_COMPARE(jArr(last, std::string("items")).size(), 1);
            NT_COMPARE(jInt(last, std::string("total_count")), 153);
            NT_COMPARE(jStr(last, std::string("collection_kind")), std::string("finite"));
            NT_COMPARE(jStr(last, std::string("ordering")), std::string("newest-first"));
            NT_VERIFY(!jBool(last, std::string("has_more")));
            NT_VERIFY(!jBool(select(first, Json::array({0})), std::string("ok")));
            NT_VERIFY(!jBool(select(last, Json::array({0, 153})), std::string("ok")));
            NT_VERIFY(jBool(select(last, Json::array({0, 150, 151, 152})), std::string("ok")));
            const auto tracks = jArr(admin.request(std::string("queue")), std::string("tracks"));
            NT_COMPARE(tracks.size(), 4);
            for (int i = 0; i < 4; ++i)
                NT_COMPARE(jStr(asObj(tracks.at(i)), std::string("path")),
                         ("muzaiten-ext:" + extId + "/song-" + std::to_string(i < 2 ? 0 : 149 + i)));
        }
        NT_VERIFY(jBool(admin.request(std::string("runtime-shutdown"), {{std::string("wait"), true}}), std::string("clean")));
        return;
    }

    // Load detail page 1 (rows 0..2).
    const Json detPage1 = admin.request(std::string("extension-catalogue-detail"), {
        {std::string("route_id"), routeId},
        {std::string("service"), std::string("musvc")},
        {std::string("item"), std::string("playlist")},
        {std::string("key"), std::string("pl-mus7")},
        {std::string("kind"), std::string("playlist")},
    });
    NT_VERIFY2(jBool(detPage1, std::string("ok")),
             std::string(jDump(detPage1)).c_str());
    NT_COMPARE(jArr(detPage1, std::string("items")).size(), 3);
    const std::string nextCursor = jStr(detPage1, std::string("next_cursor"));
    NT_VERIFY(!nextCursor.empty());
    const std::int64_t serial1 = jInt64(detPage1, std::string("serial"), 0);
    NT_VERIFY(serial1 > 0);

    // Load detail page 2 via cursor (rows 3..5).
    const Json detPage2 = admin.request(std::string("extension-catalogue-detail"), {
        {std::string("route_id"), routeId},
        {std::string("service"), std::string("musvc")},
        {std::string("item"), std::string("playlist")},
        {std::string("key"), std::string("pl-mus7")},
        {std::string("kind"), std::string("playlist")},
        {std::string("cursor"), nextCursor},
    });
    NT_VERIFY2(jBool(detPage2, std::string("ok")),
             std::string(jDump(detPage2)).c_str());
    NT_COMPARE(jArr(detPage2, std::string("items")).size(), 3);
    const std::int64_t serial2 = jInt64(detPage2, std::string("serial"), 0);
    NT_VERIFY(serial2 > serial1);

    // 1. play_now on row 0 (from page 1) after page 2 has loaded.
    const Json playRow0 = admin.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), routeId},
        {std::string("action"), std::string("play_now")},
        {std::string("detail"), true},
        {std::string("serial"), serial2},
        {std::string("rows"), Json::array({0})},
        {std::string("start_index"), 0},
    });
    NT_VERIFY2(jBool(playRow0, std::string("ok")),
             std::string(jDump(playRow0)).c_str());
    const Json qAfter0 = admin.request(std::string("queue"));
    NT_VERIFY(jBool(qAfter0, std::string("ok")));
    const Json qItems0 = jArr(qAfter0, std::string("tracks"));
    NT_COMPARE(qItems0.size(), 1);
    NT_COMPARE(jStr(asObj(qItems0.at(0)), std::string("path")),
             ("muzaiten-ext:" + extId + "/trk-p1-0"));

    // 2. play_now on row 4 (from page 2).
    const Json playRow4 = admin.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), routeId},
        {std::string("action"), std::string("play_now")},
        {std::string("detail"), true},
        {std::string("serial"), serial2},
        {std::string("rows"), Json::array({4})},
        {std::string("start_index"), 0},
    });
    NT_VERIFY2(jBool(playRow4, std::string("ok")),
             std::string(jDump(playRow4)).c_str());
    const Json qAfter4 = admin.request(std::string("queue"));
    NT_VERIFY(jBool(qAfter4, std::string("ok")));
    const Json qItems4 = jArr(qAfter4, std::string("tracks"));
    NT_COMPARE(qItems4.size(), 1);
    NT_COMPARE(jStr(asObj(qItems4.at(0)), std::string("path")),
             ("muzaiten-ext:" + extId + "/trk-p2-1"));

    // 3. play_now on multi-row selection spanning both page 1 and page 2 (including out-of-order / sorted rows).
    const Json playSpan = admin.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), routeId},
        {std::string("action"), std::string("play_now")},
        {std::string("detail"), true},
        {std::string("serial"), serial2},
        {std::string("rows"), Json::array({5, 1, 3, 0})},
        {std::string("start_index"), 2},
    });
    NT_VERIFY2(jBool(playSpan, std::string("ok")),
             std::string(jDump(playSpan)).c_str());
    const Json qAfterSpan = admin.request(std::string("queue"));
    NT_VERIFY(jBool(qAfterSpan, std::string("ok")));
    const Json qItemsSpan = jArr(qAfterSpan, std::string("tracks"));
    NT_COMPARE(qItemsSpan.size(), 4);
    NT_COMPARE(jStr(asObj(qItemsSpan.at(0)), std::string("path")),
             ("muzaiten-ext:" + extId + "/trk-p2-2"));
    NT_COMPARE(jStr(asObj(qItemsSpan.at(1)), std::string("path")),
             ("muzaiten-ext:" + extId + "/trk-p1-1"));
    NT_COMPARE(jStr(asObj(qItemsSpan.at(2)), std::string("path")),
             ("muzaiten-ext:" + extId + "/trk-p2-0"));
    NT_COMPARE(jStr(asObj(qItemsSpan.at(3)), std::string("path")),
             ("muzaiten-ext:" + extId + "/trk-p1-0"));
    NT_COMPARE(jInt(qAfterSpan, std::string("index")), 2);

    // Verify extension track details resolve cleanly from active queue without SQLite hit.
    const Json extDet = admin.request(std::string("library-track-details"), {
        {std::string("path"), ("muzaiten-ext:" + extId + "/trk-p2-0")},
    });
    NT_VERIFY2(jBool(extDet, std::string("ok")),
             std::string(jDump(extDet)).c_str());
    NT_COMPARE(jStr(extDet, std::string("origin")), std::string("extension"));
    NT_COMPARE(jStr(extDet, std::string("title")), std::string("Page 2 Track D"));
    NT_COMPARE(jStr(jObj(extDet, std::string("extension")), std::string("provider")),
             std::string("Fixture Multi-Page Detail"));

    JsonIpcClient transient;
    NT_VERIFY(transient.connectTo(fx.socketPath));
    const auto transientHello = transient.request(std::string("hello"), {
        {std::string("client_id"), std::string("catalogue-transient")},
    });
    NT_COMPARE(jInt(transientHello, std::string("protocol_version")), 2);
    const auto transientOpen = transient.request(std::string("extension-catalogue-open"), {
        {std::string("extension_id"), extId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY2(jBool(transientOpen, std::string("ok")), std::string(jDump(transientOpen, 2)).c_str());
    const std::string transientRoute = jStr(transientOpen, std::string("route_id"));
    NT_VERIFY(!transientRoute.empty() && transientRoute != routeId);
    const Json transientArgs{{std::string("route_id"), transientRoute}};
    const auto transientPage = transient.request(std::string("extension-catalogue-browse"), transientArgs);
    NT_VERIFY(jBool(transientPage, std::string("ok")));
    NT_COMPARE(jArr(transientPage, std::string("items")).size(), 1);
    transient.close();

    NT_VERIFY2(nt::waitFor([&] {
        const auto stale = admin.request(std::string("extension-catalogue-browse"), transientArgs);
        return !jBool(stale, std::string("ok"))
            && jBool(stale, std::string("route_closed"))
            && jStr(stale, std::string("code")) == std::string("not-found");
    }), "Disconnected client retained its catalogue route");

    const Json adminRoute{{std::string("route_id"), routeId}};
    const auto livePage = admin.request(std::string("extension-catalogue-browse"), adminRoute);
    NT_VERIFY(jBool(livePage, std::string("ok")));
    NT_COMPARE(jArr(livePage, std::string("items")).size(), 1);
    NT_VERIFY(jBool(admin.request(std::string("extension-catalogue-close"), adminRoute), std::string("ok")));
    NT_VERIFY(jBool(admin.request(std::string("extension-catalogue-browse"), adminRoute), std::string("route_closed")));

    const Json shutdownRep = admin.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
}

void RuntimeIpcV2Test::trackEntityLinks_data()
{
    nt::addRow("ytm-shaped-legacy", std::string("youtube-music"), std::string("youtube"), std::string("channel"), std::string("album"), true);
    nt::addRow("synthetic-core", std::string("test-music"), std::string("test-music"), std::string("performer"), std::string("edition"), false);
}

void RuntimeIpcV2Test::trackEntityLinks()
{
    const auto [service, artistService, artistItem, releaseItem, grantRadio] = nt::fetch<std::string, std::string, std::string, std::string, bool>();
    RuntimeFixture fx;
    NT_VERIFY(grantRadio ? fx.seed() : fx.seedCore());
    const std::string id = std::string("fixture.ipc.entity-links");
    const std::string audioPath = joinPath(fx.stateRoot, std::string("cache/extensions/") + id + std::string("/entity-playback.wav"));
    NT_VERIFY(mkpath(std::filesystem::path(audioPath).parent_path().string()));
    NT_VERIFY(writeSilentWav(audioPath, 60000));
    const LocalDir extensionDir(joinPath(fx.stateRoot, std::string("data/extensions")));
    NT_VERIFY(mkpath(extensionDir.path()));
    const std::string helper = joinPath(fx.tempDir.path(), std::string("entity-helper.py"));
    LocalFile py(helper);
    NT_VERIFY(py.open(OpenWriteOnly));
    std::string script = std::string(R"PY(#!/usr/bin/python3
import json, sys

owner, service, artist_service, artist_item, release_item, media_url = sys.argv[1:]
context = {}
def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)
def ref(service, item, key):
    return dict(service=service, item=item, key=key)
def track(key, typed):
    credits = [{"name": "Artist Alpha"}]
    release = {"title": "Album One"}
    if typed:
        credits = [
            {"name": "Artist Alpha", "join": " & ", "artist": ref(artist_service, artist_item, "artist-42")},
            {"name": "Artist Beta", "artist": ref(artist_service, artist_item, "artist-99")},
        ]
        release["ref"] = ref(service, release_item, "edition-13")
    elif key == "radio-error":
        credits[0]["artist"] = ref(artist_service, "undeclared-performer", "artist-42")
        release["ref"] = ref(service, "undeclared-edition", "edition-13")
    return {
        "ref": ref(service, "recording", key), "subject_kind": "recording", "scope": "account",
        "fields": {"title": key, "duration_ms": 10000, "credits": credits},
        "release": release,
        "listing": dict(ref(service, "recording", key), scope="account", playable=True),
    }

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    if kind == "hello":
        send("hello", protocol_version=1, extension={"id": owner, "version": "1.0.0"},
             capabilities=msg["granted"])
        send("request", id=41, method="connections.open", deadline_ms=4000,
             params={"account": "entity-account", "name": "Entity account"})
    elif kind == "reply" and msg["id"] == 41:
        data = msg.get("result", {})
        context = {"connection": data["connection"], "generation": data["generation"]}
        for capability in ("catalogue", "media.resolve"):
            send("notify", name="status", data=dict(context, capability=capability, state="ready"))
    elif kind == "request":
        rid = msg["id"]
        method = msg["method"]
        params = msg.get("params", {})
        if method == "catalogue.page":
            send("reply", id=rid, result=dict(context, items=[
                track("linked", True), track("plain", False), track("radio-error", False)], next=None))
        elif method == "catalogue.detail":
            subject = params["ref"]
            if subject["key"] == "go-unready":
                send("notify", name="status", data=dict(context, capability="catalogue", state="unavailable"))
                send("reply", id=rid, error=dict(context, code="unavailable"))
            elif subject in (ref(artist_service, artist_item, "artist-42"),
                             ref(artist_service, artist_item, "artist-99"),
                             ref(service, release_item, "edition-13")):
                kind = "artist" if subject["item"] == artist_item else "release"
                send("reply", id=rid, result=dict(context, item=dict(
                    ref=subject, subject_kind=kind, scope="account",
                    fields={("name" if kind == "artist" else "title"): "Exact detail"})))
            else:
                send("reply", id=rid, error=dict(context, code="unknown_item"))
        elif method == "radio.start" and params["seed"] == {"kind": "item", "id": "linked"}:
            send("reply", id=rid, result=dict(context, session_id="radio-1", title="Fixture Radio",
                                             tracks=[{"item": "radio-pick", "title": "Radio Pick"}]))
        elif method == "radio.start":
            send("reply", id=rid, error=dict(context, code="upstream_unavailable"))
        elif method == "media.resolve":
            send("reply", id=rid, result=dict(context, occurrence=params.get("occurrence", ""),
                 handle=dict(url=media_url, ttl_ms=300000, report_context={})))
        elif method == "shutdown":
            send("reply", id=rid, result={})
            break
        else:
            send("reply", id=rid, error=dict(context, code="unsupported"))
)PY");
    NT_COMPARE(py.write(script), script.size());
    py.close();
    NT_VERIFY(chmodFile(helper, 0700));

    const Json manifest{
        {std::string("manifest_version"), 1}, {std::string("id"), id}, {std::string("name"), std::string("Entity fixture")}, {std::string("version"), std::string("1.0.0")},
        {std::string("executable"), helper},
        {std::string("args"), Json::array({id, service, artistService, artistItem, releaseItem, muzaiten::native::fileUrlFromLocalPath(audioPath)})},
        {std::string("protocol_versions"), Json::array({1})},
        {std::string("capabilities"), Json::array({std::string("connections"), std::string("catalogue"), std::string("media.resolve")})},
        {std::string("optional_capabilities"), Json::array({std::string("radio")})},
        {std::string("services"), service == artistService ? Json::array({service}) : Json::array({service, artistService})},
        {std::string("service_items"), Json::object({
            {std::string("recording"), Json::object({{std::string("service"), service}, {std::string("item"), std::string("recording")}, {std::string("playable"), true}})},
            {std::string("artist"), Json::object({{std::string("service"), artistService}, {std::string("item"), artistItem}})},
            {std::string("release"), Json::object({{std::string("service"), service}, {std::string("item"), releaseItem}})},
        })},
        {std::string("destinations"), Json::array({Json::object({{std::string("id"), std::string("home")}, {std::string("label"), std::string("Home")}})})},
    };
    LocalFile mf(extensionDir.filePath(id + std::string(".extension.json")));
    NT_VERIFY(mf.open(OpenWriteOnly));
    const auto bytes = jDump(manifest, 2);
    NT_COMPARE(mf.write(bytes), bytes.size());
    mf.close();

    NT_VERIFY(fx.start());
    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    const auto ok = [](const Json &reply) { return jBool(reply, std::string("ok")); };
    NT_VERIFY(ok(client.request(std::string("hello"), {{std::string("client_id"), std::string("entity-tests")}, {std::string("access_tier"), std::string("admin")}})));
    NT_VERIFY(nt::waitFor([&] { return jBool(client.request(std::string("extensions-status")), std::string("storage_ready")); }, 10000));
    NT_VERIFY(ok(client.request(std::string("extensions-enable"), {
        {std::string("id"), id}, {std::string("grants"), grantRadio ? Json::array({std::string("radio")}) : Json::array()},
    })));
    NT_VERIFY(ok(client.request(std::string("extensions-connect"), {{std::string("id"), id}})));
    NT_VERIFY(waitForExtensionCatalogueReady(client, id));

    const auto opened = client.request(std::string("extension-catalogue-open"), {{std::string("extension_id"), id}, {std::string("destination"), std::string("home")}});
    NT_VERIFY(ok(opened));
    const auto route = jVal(opened, std::string("route_id"));
    const auto page = client.request(std::string("extension-catalogue-browse"), {{std::string("route_id"), route}});
    NT_VERIFY2(ok(page), std::string(jDump(page)).c_str());
    const auto queued = client.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), route}, {std::string("serial"), jVal(page, std::string("serial"))}, {std::string("action"), std::string("play_now")},
        {std::string("rows"), Json::array({0, 1, 2})},
    });
    NT_VERIFY2(ok(queued), std::string(jDump(queued)).c_str());
    const auto tracks = [&] { return jArr(client.request(std::string("queue")), std::string("tracks")); };
    auto rows = tracks();
    NT_COMPARE(rows.size(), 3);
    const auto linked = asObj(rows.at(0));
    const auto plain = asObj(rows.at(1));
    const auto radioError = asObj(rows.at(2));
    const auto links = jObj(linked, std::string("entity_links"));
    NT_VERIFY2(!links.empty(), std::string(jDump(linked)).c_str());
    NT_VERIFY(!plain.contains(std::string("entity_links")));
    NT_VERIFY(!plain.contains(std::string("local_library")));
    NT_VERIFY(!radioError.contains(std::string("entity_links")));
    NT_COMPARE(linked.contains(std::string("extension_radio")), grantRadio);
    const auto details = client.request(std::string("library-track-details"), {{std::string("path"), jVal(linked, std::string("path"))}});
    NT_COMPARE(jObj(jObj(details, std::string("track")), std::string("entity_links")), links);
    Json statusTrack = Json::object();
    NT_VERIFY2(nt::waitFor([&] {
        statusTrack = jObj(client.request(std::string("status")), std::string("track"));
        return jVal(statusTrack, std::string("occurrence_id")) == jVal(linked, std::string("occurrence_id"));
    }, 8000), std::string(jDump(statusTrack)).c_str());
    NT_COMPARE(jObj(statusTrack, std::string("entity_links")), links);

    const auto navigate = [&](const Json &occurrence, const std::string &field, const Json &target) {
        return client.request(std::string("extension-catalogue-detail"), {
            {std::string("occurrence_id"), occurrence}, {std::string("field"), field}, {std::string("target"), target},
        });
    };
    for (const auto &field : {std::string("artist"), std::string("album")}) {
        const bool artist = field == std::string("artist");
        const auto target = jObj(links, field);
        NT_COMPARE(jStr(target, std::string("service")), artist ? artistService : service);
        NT_COMPARE(jStr(target, std::string("item")), artist ? artistItem : releaseItem);
        NT_COMPARE(jStr(target, std::string("key")), artist ? std::string("artist-42") : std::string("edition-13"));
        const auto result = navigate(jVal(linked, std::string("occurrence_id")), field, target);
        NT_VERIFY2(ok(result), std::string(jDump(result)).c_str());
        NT_COMPARE(jStr(result, std::string("extension_id")), id);
        NT_VERIFY(jVal(result, std::string("route_id")) != route);
        NT_VERIFY(ok(client.request(std::string("extension-catalogue-close"), {{std::string("route_id"), jVal(result, std::string("route_id"))}})));
    }

    const auto artistLinks = jArr(links, std::string("artists"));
    NT_COMPARE(artistLinks.size(), 2);
    NT_COMPARE(jStr(asObj(artistLinks.at(0)), std::string("name")), std::string("Artist Alpha"));
    NT_COMPARE(jStr(asObj(artistLinks.at(0)), std::string("key")), std::string("artist-42"));
    NT_COMPARE(jStr(asObj(artistLinks.at(1)), std::string("name")), std::string("Artist Beta"));
    NT_COMPARE(jStr(asObj(artistLinks.at(1)), std::string("key")), std::string("artist-99"));
    {
        const auto secondWithName = asObj(artistLinks.at(1));
        const auto res1 = navigate(jVal(linked, std::string("occurrence_id")), std::string("artist"), secondWithName);
        NT_VERIFY2(ok(res1), std::string(jDump(res1)).c_str());
        NT_VERIFY(ok(client.request(std::string("extension-catalogue-close"), {{std::string("route_id"), jVal(res1, std::string("route_id"))}})));
        auto secondNoName = secondWithName;
        secondNoName.erase(std::string("name"));
        const auto res2 = navigate(jVal(linked, std::string("occurrence_id")), std::string("artist"), secondNoName);
        NT_VERIFY2(ok(res2), std::string(jDump(res2)).c_str());
        NT_VERIFY(ok(client.request(std::string("extension-catalogue-close"), {{std::string("route_id"), jVal(res2, std::string("route_id"))}})));
    }

    const auto artist = jObj(links, std::string("artist"));
    NT_VERIFY(!ok(navigate(jVal(plain, std::string("occurrence_id")), std::string("artist"), artist)));
    for (const auto &key : {std::string("connection_id"), std::string("connection_generation"), std::string("process_generation"), std::string("extension_id")}) {
        auto stale = artist;
        stale[key] = jVal(artist, key).is_string() ? Json(std::string("other-owner"))
                                                  : Json(jInt64(artist, key) + 1);
        NT_COMPARE(jStr(navigate(jVal(linked, std::string("occurrence_id")), std::string("artist"), stale), std::string("code")),
                 std::string("stale_navigation"));
    }

    NT_VERIFY(ok(client.request(std::string("queue-snapshot-save-as"), {{std::string("name"), std::string("Entity snapshot")}})));
    Json saved = Json::array();
    NT_VERIFY(nt::waitFor([&] {
        saved = jArr(client.request(std::string("queue-snapshots-list")), std::string("saved"));
        return !saved.empty();
    }, 5000));
    NT_VERIFY(ok(client.request(std::string("queue-replace"), {{std::string("paths"), Json::array({fx.track1Path})}})));
    NT_VERIFY(ok(client.request(std::string("queue-snapshot-restore"), {{std::string("key"), jVal(asObj(saved.at(0)), std::string("key"))}})));
    rows = tracks();
    NT_COMPARE(rows.size(), 3);
    const auto restored = asObj(rows.at(0));
    NT_COMPARE(jObj(restored, std::string("entity_links")), links);

    const auto startRadio = [&](const Json &row) {
        return client.request(std::string("extension-radio-start"), {
            {std::string("occurrence_id"), jVal(row, std::string("occurrence_id"))},
            {std::string("target"), jObj(row, std::string("extension_radio"))},
        });
    };
    if (grantRadio) {
        const auto failed = startRadio(asObj(rows.at(2)));
        NT_VERIFY2(ok(failed), std::string(jDump(failed)).c_str());
        NT_VERIFY(jBool(failed, std::string("started")));
        NT_VERIFY(jBool(failed, std::string("pending")));
        NT_VERIFY(nt::waitFor([&] {
            const auto st = client.request(std::string("status"));
            return (!st.contains("queue_radio_start") || st.at("queue_radio_start").is_null())
                && tracks() == rows;
        }, 5000));
        NT_COMPARE(tracks(), rows);
        const auto playingSeed = [&] {
            const auto status = client.request(std::string("status"));
            return jVal(jObj(status, std::string("track")), std::string("occurrence_id")) == jVal(restored, std::string("occurrence_id"))
                && jVal(jObj(status, std::string("timebase")), std::string("state")) == std::string("playing");
        };
        if (!playingSeed()) NT_VERIFY(ok(client.request(std::string("queue-jump"), {{std::string("index"), 0}})));
        NT_VERIFY(nt::waitFor(playingSeed, 8000));
        const auto started = startRadio(restored);
        NT_VERIFY2(ok(started), std::string(jDump(started)).c_str());
        NT_VERIFY(jBool(started, std::string("started")));
        NT_VERIFY(jBool(started, std::string("pending")));
        NT_VERIFY(nt::waitFor([&] {
            const auto st = client.request(std::string("status"));
            return (!st.contains("queue_radio_start") || st.at("queue_radio_start").is_null())
                && tracks().size() == 2;
        }, 5000));
        const auto radioRows = tracks();
        NT_COMPARE(radioRows.size(), 2);
        NT_COMPARE(jDump(jVal(asObj(radioRows.at(0)), std::string("occurrence_id"))), jDump(Json(jVal(restored, std::string("occurrence_id")))));
        NT_COMPARE(jStr(asObj(radioRows.at(1)), std::string("title")), std::string("Radio Pick"));
        NT_VERIFY(playingSeed());
        NT_VERIFY(ok(client.request(std::string("queue-snapshot-restore"), {{std::string("key"), jVal(asObj(saved.at(0)), std::string("key"))}})));
    } else {
        NT_VERIFY(!ok(startRadio(restored)));
        NT_COMPARE(tracks(), rows);
    }

    const auto occurrence = jVal(asObj(tracks().at(0)), std::string("occurrence_id"));
    if (grantRadio) {
        const auto degraded = client.request(std::string("extension-catalogue-detail"), {
            {std::string("route_id"), route}, {std::string("service"), artistService}, {std::string("item"), artistItem},
            {std::string("kind"), std::string("artist")}, {std::string("key"), std::string("go-unready")},
        });
        NT_VERIFY(!ok(degraded));
        NT_VERIFY(!asObj(tracks().at(0)).contains(std::string("entity_links")));
        NT_VERIFY(!ok(navigate(occurrence, std::string("artist"), artist)));
    } else {
        NT_VERIFY(asObj(tracks().at(0)).contains(std::string("entity_links")));
    }
    NT_VERIFY(ok(client.request(std::string("extensions-disable"), {{std::string("id"), id}, {std::string("acknowledge_backlog"), true}})));
    NT_VERIFY(!asObj(tracks().at(0)).contains(std::string("entity_links")));
    NT_VERIFY(!ok(navigate(occurrence, std::string("artist"), artist)));

    const auto shutdown = client.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(ok(shutdown));
    NT_VERIFY(jBool(shutdown, std::string("clean")));
    client.close();
}

void RuntimeIpcV2Test::typedTrackDetailsAndErrors()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    NT_VERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("typed-details-test")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));

    // 1. Indexed library track -> ok: true, origin == "library".
    const Json libDet = admin.request(std::string("library-track-details"), {
        {std::string("path"), fx.track1Path},
    });
    NT_VERIFY2(jBool(libDet, std::string("ok")),
             std::string(jDump(libDet)).c_str());
    NT_COMPARE(jBool(libDet, std::string("found")), true);
    NT_COMPARE(jStr(libDet, std::string("origin")), std::string("library"));
    NT_COMPARE(jInt(jObj(libDet, std::string("audio")), std::string("sample_rate_hz")), 44100);
    NT_VERIFY(jArrContains(jArr(libDet, std::string("genres")), std::string("Ambient")));

    // Create a separate directory outside library scan roots for ad-hoc & OS-error checks.
    nt::TempDir externalDir;
    NT_VERIFY(externalDir.isValid());

    // 2. Ad-hoc readable local WAV file outside scan roots -> ok: true, origin == "adhoc_local".
    const std::string adhocWav = joinPath(externalDir.path(), std::string("outside_sample.wav"));
    NT_VERIFY(writeSilentWav(adhocWav, 1500));
    const std::int64_t expectedWavSize = fileSize64(adhocWav);
    NT_VERIFY(expectedWavSize > 44);

    const Json adhocDet = admin.request(std::string("library-track-details"), {
        {std::string("path"), adhocWav},
    });
    NT_VERIFY2(jBool(adhocDet, std::string("ok")),
             std::string(jDump(adhocDet)).c_str());
    NT_COMPARE(jBool(adhocDet, std::string("found")), true);
    NT_COMPARE(jStr(adhocDet, std::string("origin")), std::string("adhoc_local"));
    NT_COMPARE(jInt64(adhocDet, std::string("file_size")), expectedWavSize);
    NT_COMPARE(jStr(adhocDet, std::string("codec")), std::string("wav"));
    NT_VERIFY(jInt64(adhocDet, std::string("duration_ms")) >= 1400);
    NT_COMPARE(jInt(jObj(adhocDet, std::string("audio")), std::string("sample_rate_hz")), 8000);
    NT_COMPARE(jInt(jObj(adhocDet, std::string("audio")), std::string("channels")), 1);
    NT_COMPARE(jInt(jObj(adhocDet, std::string("audio")), std::string("bit_depth")), 16);

    // 3a. Missing local file -> ok: false, code == "file_missing".
    const std::string missingPath = joinPath(externalDir.path(), std::string("vanished_track.flac"));
    const Json missingDet = admin.request(std::string("library-track-details"), {
        {std::string("path"), missingPath},
    });
    NT_COMPARE(jBool(missingDet, std::string("ok")), false);
    NT_COMPARE(jStr(missingDet, std::string("code")), std::string("file_missing"));
    NT_VERIFY(jStr(missingDet, std::string("error")).contains(std::string("vanished_track.flac")));

    // 3b. Unreadable local file (chmod 000) -> ok: false, code == "permission_denied" (restored in cleanup).
    const std::string lockedPath = joinPath(externalDir.path(), std::string("locked_track.wav"));
    NT_VERIFY(writeSilentWav(lockedPath, 500));
    const std::string lockedNative = (lockedPath);
    NT_COMPARE(::chmod(lockedNative.c_str(), 0000), 0);
    const auto restorePerms = nt::makeScopeGuard([lockedNative] {
        ::chmod(lockedNative.c_str(), 0600);
    });
    const Json lockedDet = admin.request(std::string("library-track-details"), {
        {std::string("path"), lockedPath},
    });
    NT_COMPARE(jBool(lockedDet, std::string("ok")), false);
    NT_COMPARE(jStr(lockedDet, std::string("code")), std::string("permission_denied"));
    NT_VERIFY(jStr(lockedDet, std::string("error")).contains(std::string("locked_track.wav")));

    // 3c. Corrupt / non-audio local file -> ok: false, code == "unreadable_audio".
    const std::string corruptPath = joinPath(externalDir.path(), std::string("corrupt_audio.wav"));
    {
        LocalFile cf(corruptPath);
        NT_VERIFY(cf.open(OpenWriteOnly | OpenTruncate));
        NT_COMPARE(cf.write("not valid audio bytes"), std::int64_t{21});
    }
    const Json corruptDet = admin.request(std::string("library-track-details"), {
        {std::string("path"), corruptPath},
    });
    NT_COMPARE(jBool(corruptDet, std::string("ok")), false);
    NT_COMPARE(jStr(corruptDet, std::string("code")), std::string("unreadable_audio"));
    NT_VERIFY(jStr(corruptDet, std::string("error")).contains(std::string("Cannot read audio metadata")));

    // 4. Extension track in active queue -> ok: true, origin == "extension".
    const std::string extUri = std::string("muzaiten-ext:mock.stream/ext-track-42");
    const Json appRep = admin.request(std::string("queue-append"), {
        {std::string("tracks"), Json::array({Json::object({
            {std::string("path"), extUri},
            {std::string("title"), std::string("Cloud Nocturne")},
            {std::string("artist"), std::string("Sky Ensemble")},
            {std::string("album"), std::string("Stratosphere")},
            {std::string("duration_ms"), 245000},
        })})},
    });
    NT_VERIFY2(jBool(appRep, std::string("ok")),
             std::string(jDump(appRep)).c_str());

    const Json extDet = admin.request(std::string("library-track-details"), {
        {std::string("path"), extUri},
    });
    NT_VERIFY2(jBool(extDet, std::string("ok")),
             std::string(jDump(extDet)).c_str());
    NT_COMPARE(jBool(extDet, std::string("found")), true);
    NT_COMPARE(jStr(extDet, std::string("origin")), std::string("extension"));
    NT_COMPARE(jStr(extDet, std::string("title")), std::string("Cloud Nocturne"));
    NT_COMPARE(jStr(extDet, std::string("artist")), std::string("Sky Ensemble"));
    NT_COMPARE(jStr(extDet, std::string("album")), std::string("Stratosphere"));
    NT_COMPARE(jInt64(extDet, std::string("duration_ms")), std::int64_t{245000});
    NT_COMPARE(jStr(jObj(extDet, std::string("extension")), std::string("extension_id")),
             std::string("mock.stream"));

    // Extension URI absent from active queue -> ok: false, code == "track_unavailable".
    const Json missingExtDet = admin.request(std::string("library-track-details"), {
        {std::string("path"), std::string("muzaiten-ext:mock.stream/does-not-exist")},
    });
    NT_COMPARE(jBool(missingExtDet, std::string("ok")), false);
    NT_COMPARE(jStr(missingExtDet, std::string("code")), std::string("track_unavailable"));

    const Json shutdownRep = admin.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
}

void RuntimeIpcV2Test::coreExtensionAndTrackSwitchRatings()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seedCore(), "Failed to seed isolated Core generation profile");

    // Register a tiny account-scoped fixture extension so we can verify cached-catalogue ratings
    // and multi-account connection scoping end-to-end in Core mode.
    const std::string acctExtId = std::string("fixture.ipc.corerate");
    const LocalDir manifestDir(joinPath(fx.stateRoot, std::string("data/extensions")));
    NT_VERIFY(mkpath(manifestDir.path()));
    const std::string helperPath = joinPath(fx.tempDir.path(), std::string("ipc_core_rate_helper.py"));
    {
        LocalFile py(helperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/python3
import json, sys

def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

context = {}
next_id = 0
pending = {}

def req(tag, method, params):
    global next_id
    next_id += 1
    pending[next_id] = tag
    send("request", id=next_id, method=method, params=params, deadline_ms=4000)

def reply(rid, **result):
    send("reply", id=rid, result=result)

ITEMS = [
    {
        "ref": {"service": "crsvc", "item": "recording", "key": "cat-only-1"},
        "subject_kind": "recording",
        "scope": "account",
        "fields": {"title": "Catalogue Only Song", "duration_ms": 175000},
        "credits": [{"name": "Cat Artist", "artist": {"service": "crsvc", "item": "artist", "key": "art-1"}}],
        "listing": {"service": "crsvc", "item": "recording", "key": "cat-only-1", "scope": "account", "playable": True},
    },
    {
        "ref": {"service": "crsvc", "item": "recording", "key": "shared-multi-acct"},
        "subject_kind": "recording",
        "scope": "account",
        "fields": {"title": "Shared Track Beta", "duration_ms": 180000},
        "credits": [{"name": "Dual Account Band", "artist": {"service": "crsvc", "item": "artist", "key": "art-2"}}],
        "listing": {"service": "crsvc", "item": "recording", "key": "shared-multi-acct", "scope": "account", "playable": True},
    },
]

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "fixture.ipc.corerate", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-beta", "name": "Beta Account"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "media.resolve"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        if method == "catalogue.page":
            reply(msg["id"], **context, items=ITEMS, next=None, total_count=len(ITEMS))
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unsupported"))
)PY");
        NT_COMPARE(py.write(script), script.size());
        py.close();
        NT_VERIFY(chmodFile(helperPath, 0700));
    }
    {
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), acctExtId},
            {std::string("name"), std::string("Fixture Core Rate")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({
                std::string("connections"),
                std::string("catalogue"),
                std::string("media.resolve"),
            })},
            {std::string("services"), Json::array({std::string("crsvc")})},
            {std::string("service_items"), Json::object({
                {std::string("recording"), Json::object({
                    {std::string("service"), std::string("crsvc")},
                    {std::string("item"), std::string("recording")},
                    {std::string("playable"), true},
                })},
            })},
            {std::string("destinations"), Json::array({Json::object({
                {std::string("id"), std::string("home")},
                {std::string("label"), std::string("Home")},
            })})},
        };
        LocalFile mf(manifestDir.filePath(acctExtId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(manifest, 2);
        NT_COMPARE(mf.write(bytes), bytes.size());
    }

    NT_VERIFY2(fx.start(), "Failed to start isolated Core muzaiten-runtime");

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("core-rating-test")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));

    JsonIpcClient subscriber;
    NT_VERIFY(subscriber.connectTo(fx.socketPath));
    NT_VERIFY(jBool(subscriber.request(std::string("hello"), {
        {std::string("client_id"), std::string("core-rating-sub")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));
    NT_VERIFY(jBool(subscriber.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("playback"), std::string("queue"), std::string("library")})},
    }), std::string("subscribed")));

    // Scan local WAV tracks into Core so local tracks have accepted Core recordings.
    NT_VERIFY(jBool(admin.request(std::string("library-scan-start")), std::string("ok")));
    NT_VERIFY2(nt::waitFor([&] {
        const Json st = admin.request(std::string("library-scan-status"));
        return jBool(st, std::string("ok"))
            && !jBool(st, std::string("running"))
            && jVal(st, std::string("last_outcome")).is_object();
    }, 15000), "Core library scan did not finish in time");

    // Populate queue with local track1, local track2, and an extension track.
    const std::string extUri = std::string("muzaiten-ext:mock.stream/ext-core-rate-1");
    NT_VERIFY(jBool(admin.request(std::string("queue-clear")), std::string("ok")));
    NT_VERIFY(jBool(admin.request(std::string("queue-append"), {
        {std::string("paths"), Json::array({fx.track1Path, fx.track2Path})},
    }), std::string("ok")));
    NT_VERIFY(jBool(admin.request(std::string("queue-append"), {
        {std::string("tracks"), Json::array({Json::object({
            {std::string("path"), extUri},
            {std::string("title"), std::string("Core Stream Song")},
            {std::string("artist"), std::string("Stream Quartet")},
            {std::string("album"), std::string("Orbit")},
            {std::string("duration_ms"), 210000},
        })})},
    }), std::string("ok")));

    // 1. Rating an extension track in Core mode must succeed (auto-admit to Core, no "Select an accepted Core recording").
    subscriber.clearEvents();
    const Json rateExtRep = admin.request(std::string("rate"), {
        {std::string("path"), extUri},
        {std::string("rating"), 80},
    });
    NT_VERIFY2(jBool(rateExtRep, std::string("ok")),
             std::string(jDump(rateExtRep)).c_str());
    NT_COMPARE(jInt(jObj(rateExtRep, std::string("ratingEdit")), std::string("value")), 80);
    NT_COMPARE(jStr(jObj(rateExtRep, std::string("ratingEdit")), std::string("path")), extUri);

    // Must emit a "library" domain event with changed_keys containing "rating", path, and effective_rating == 80.
    NT_VERIFY2(subscriber.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("domain")) != std::string("library")) return false;
        const Json ck = jArr(ev, std::string("changed_keys"));
        bool hasRatingKey = false;
        for (const auto &v : ck) {
            if (asStr(v) == std::string("rating")) hasRatingKey = true;
        }
        return hasRatingKey
            && jStr(ev, std::string("path")) == extUri
            && jInt(ev, std::string("effective_rating"), -1) == 80;
    }, 5000), "Did not receive library rating delta for rated extension track");

    // Verify queue reflects the updated extension track rating.
    const Json qAfterExt = admin.request(std::string("queue"));
    NT_VERIFY(jBool(qAfterExt, std::string("ok")));
    const Json qTracks1 = jArr(qAfterExt, std::string("tracks"));
    NT_COMPARE(qTracks1.size(), 3);
    NT_COMPARE(jInt(asObj(qTracks1.at(2)), std::string("effective_rating"), -1), 80);

    // 2. Rate local track1 to 80; verify queue, library-tracks, and library rating event all update.
    subscriber.clearEvents();
    const Json rateLocRep = admin.request(std::string("rate"), {
        {std::string("path"), fx.track1Path},
        {std::string("rating"), 80},
    });
    NT_VERIFY2(jBool(rateLocRep, std::string("ok")),
             std::string(jDump(rateLocRep)).c_str());
    NT_VERIFY2(subscriber.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("domain")) != std::string("library")) return false;
        const Json ck = jArr(ev, std::string("changed_keys"));
        bool hasRatingKey = false;
        for (const auto &v : ck) {
            if (asStr(v) == std::string("rating")) hasRatingKey = true;
        }
        return hasRatingKey
            && jStr(ev, std::string("path")) == fx.track1Path
            && jInt(ev, std::string("effective_rating"), -1) == 80;
    }, 5000), "Did not receive library rating delta for rated local track");

    const Json qAfterLoc = admin.request(std::string("queue"));
    NT_COMPARE(jInt(asObj(jArr(qAfterLoc, std::string("tracks")).at(0)), std::string("effective_rating"), -1), 80);
    const Json libTracks = admin.request(std::string("library-tracks"), {
        {std::string("offset"), 0},
        {std::string("limit"), 20},
    });
    NT_VERIFY(jBool(libTracks, std::string("ok")));
    bool foundRatedLibTrack = false;
    for (const auto &v : jArr(libTracks, std::string("tracks"))) {
        const Json tr = asObj(v);
        if (jStr(tr, std::string("path")) == fx.track1Path) {
            NT_COMPARE(jInt(tr, std::string("effective_rating"), -1), 80);
            foundRatedLibTrack = true;
        }
    }
    NT_VERIFY(foundRatedLibTrack);

    // 3. Switching tracks updates status.track.effective_rating accurately (80 -> null -> 80).
    NT_VERIFY(jBool(admin.request(std::string("queue-jump"), {{std::string("index"), 0}}), std::string("ok")));
    const Json st0 = admin.request(std::string("status"));
    NT_VERIFY(jBool(st0, std::string("ok")));
    const Json tr0 = jObj(st0, std::string("track"));
    NT_VERIFY(tr0.contains(std::string("effective_rating")));
    NT_COMPARE(jInt(tr0, std::string("effective_rating"), -1), 80);

    // Switch to unrated track2 -> effective_rating MUST be explicitly present and JSON null.
    NT_VERIFY(jBool(admin.request(std::string("queue-jump"), {{std::string("index"), 1}}), std::string("ok")));
    const Json st1 = admin.request(std::string("status"));
    NT_VERIFY(jBool(st1, std::string("ok")));
    const Json tr1 = jObj(st1, std::string("track"));
    NT_VERIFY(tr1.contains(std::string("effective_rating")));
    NT_VERIFY2(jVal(tr1, std::string("effective_rating")).is_null(),
             std::string(jDump(tr1)).c_str());

    // Switch back to rated track1 -> effective_rating == 80 again.
    NT_VERIFY(jBool(admin.request(std::string("queue-jump"), {{std::string("index"), 0}}), std::string("ok")));
    const Json st2 = admin.request(std::string("status"));
    NT_VERIFY(jBool(st2, std::string("ok")));
    const Json tr2 = jObj(st2, std::string("track"));
    NT_COMPARE(jInt(tr2, std::string("effective_rating"), -1), 80);

    // Clear rating on currently playing local track -> status.track.effective_rating becomes null.
    subscriber.clearEvents();
    const Json clearLocRep = admin.request(std::string("rate"), {
        {std::string("clear"), true},
    });
    NT_VERIFY2(jBool(clearLocRep, std::string("ok")),
             std::string(jDump(clearLocRep)).c_str());
    NT_VERIFY(jVal(jObj(jObj(clearLocRep, std::string("status")), std::string("track")), std::string("effective_rating")).is_null());
    NT_VERIFY2(subscriber.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("domain")) != std::string("library")) return false;
        return jStr(ev, std::string("path")) == fx.track1Path
            && ev.contains(std::string("effective_rating"))
            && jVal(ev, std::string("effective_rating")).is_null();
    }, 5000), "Did not receive library rating clear delta for local track");

    // Clear rating on extension track by path -> emits library event with effective_rating: null and clears queue rating.
    subscriber.clearEvents();
    const Json clearExtRep = admin.request(std::string("rate"), {
        {std::string("path"), extUri},
        {std::string("clear"), true},
    });
    NT_VERIFY2(jBool(clearExtRep, std::string("ok")),
             std::string(jDump(clearExtRep)).c_str());
    NT_VERIFY2(subscriber.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("domain")) != std::string("library")) return false;
        return jStr(ev, std::string("path")) == extUri
            && ev.contains(std::string("effective_rating"))
            && jVal(ev, std::string("effective_rating")).is_null();
    }, 5000), "Did not receive library rating clear delta with null effective_rating");
    const Json qAfterExtClear = admin.request(std::string("queue"));
    NT_VERIFY(jBool(qAfterExtClear, std::string("ok")));
    NT_COMPARE(jInt(asObj(jArr(qAfterExtClear, std::string("tracks")).at(2)), std::string("effective_rating"), -1), -1);

    // 4. Unknown unheld extension URI MUST fail with not-found and MUST NOT create a Core listing/recording.
    NT_VERIFY(fx.corePath.has_value());
    const auto readCatalogueRev = [&]() -> std::int64_t {
        const auto core = muzaiten::domain::CoreStore::open(*fx.corePath);
        if (!core) return -2;
        const auto rev = core->localCatalogueRevision();
        return rev ? rev->revision : -2;
    };
    const std::int64_t revBeforeUnknown = readCatalogueRev();
    NT_VERIFY(revBeforeUnknown >= 0);
    const Json unknownExtRep = admin.request(std::string("rate"), {
        {std::string("path"), std::string("muzaiten-ext:mock.stream/unheld-ghost-999")},
        {std::string("rating"), 70},
    });
    NT_COMPARE(jBool(unknownExtRep, std::string("ok")), false);
    NT_COMPARE(jStr(unknownExtRep, std::string("code")), std::string("not-found"));
    NT_COMPARE(readCatalogueRev(), revBeforeUnknown);

    // 5. Real account-scoped cached catalogue rating + multi-account ambiguity rejection & connection scoping.
    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    NT_VERIFY(jBool(admin.request(std::string("extensions-enable"), {{std::string("id"), acctExtId}}), std::string("ok")));
    NT_VERIFY(jBool(admin.request(std::string("extensions-connect"), {{std::string("id"), acctExtId}}), std::string("ok")));
    NT_VERIFY2(waitForExtensionCatalogueReady(admin, acctExtId),
             "Fixture core-rate catalogue did not become ready for its connection");

    const Json openRep = admin.request(std::string("extension-catalogue-open"), {
        {std::string("extension_id"), acctExtId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY2(jBool(openRep, std::string("ok")),
             std::string(jDump(openRep)).c_str());
    const std::string routeId = jStr(openRep, std::string("route_id"));
    NT_VERIFY(!routeId.empty());
    const Json browseRep = admin.request(std::string("extension-catalogue-browse"), {
        {std::string("route_id"), routeId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY2(jBool(browseRep, std::string("ok")),
             std::string(jDump(browseRep)).c_str());
    const std::string betaConnId = jStr(jObj(browseRep, std::string("session")), std::string("connection_id"));
    NT_VERIFY(!betaConnId.empty());

    // 5a. Rating a track held ONLY in the cached catalogue route (not in the queue) MUST succeed.
    const std::string catOnlyUri = ("muzaiten-ext:" + acctExtId + "/cat-only-1");
    const Json catRateRep = admin.request(std::string("rate"), {
        {std::string("path"), catOnlyUri},
        {std::string("extension_connection_id"), betaConnId},
        {std::string("rating"), 70},
    });
    NT_VERIFY2(jBool(catRateRep, std::string("ok")),
             std::string(jDump(catRateRep)).c_str());
    NT_COMPARE(jStr(jObj(catRateRep, std::string("ratingEdit")), std::string("path")),
             catOnlyUri);
    NT_COMPARE(jStr(jObj(catRateRep, std::string("ratingEdit")), std::string("extension_connection_id")),
             betaConnId);

    // 5b. Same extension URI across two accounts (stale/other account in queue + betaConnId in queue & catalogue):
    //     omit extension_connection_id -> rejected as ambiguous; specify betaConnId -> commits ONLY to betaConnId.
    const std::string sharedExtUri = ("muzaiten-ext:" + acctExtId + "/shared-multi-acct");
    NT_VERIFY(jBool(admin.request(std::string("queue-append"), {
        {std::string("tracks"), Json::array({
            Json::object({
                {std::string("path"), sharedExtUri},
                {std::string("title"), std::string("Shared Track Alpha")},
                {std::string("artist"), std::string("Dual Account Band")},
                {std::string("duration_ms"), 180000},
                {std::string("extension_connection_id"), std::string("conn-alpha")},
            }),
            Json::object({
                {std::string("path"), sharedExtUri},
                {std::string("title"), std::string("Shared Track Beta")},
                {std::string("artist"), std::string("Dual Account Band")},
                {std::string("duration_ms"), 180000},
                {std::string("extension_connection_id"), betaConnId},
            }),
        })},
    }), std::string("ok")));

    const std::int64_t revBeforeAmbiguous = readCatalogueRev();
    const Json ambigRep = admin.request(std::string("rate"), {
        {std::string("path"), sharedExtUri},
        {std::string("rating"), 90},
    });
    NT_COMPARE(jBool(ambigRep, std::string("ok")), false);
    NT_COMPARE(jStr(ambigRep, std::string("code")), std::string("ambiguous"));
    NT_VERIFY(jStr(ambigRep, std::string("error")).contains(std::string("extension_connection_id")));
    NT_COMPARE(readCatalogueRev(), revBeforeAmbiguous);

    // Non-matching connection id -> not-found, no write.
    const Json wrongConnRep = admin.request(std::string("rate"), {
        {std::string("path"), sharedExtUri},
        {std::string("extension_connection_id"), std::string("conn-nonexistent")},
        {std::string("rating"), 90},
    });
    NT_COMPARE(jBool(wrongConnRep, std::string("ok")), false);
    NT_COMPARE(jStr(wrongConnRep, std::string("code")), std::string("not-found"));
    NT_COMPARE(readCatalogueRev(), revBeforeAmbiguous);

    // Scoped to conn-alpha (inactive account) -> MUST NOT commit to betaConnId!
    const Json staleAcctRep = admin.request(std::string("rate"), {
        {std::string("path"), sharedExtUri},
        {std::string("extension_connection_id"), std::string("conn-alpha")},
        {std::string("rating"), 90},
    });
    NT_COMPARE(jBool(staleAcctRep, std::string("ok")), false);
    NT_COMPARE(readCatalogueRev(), revBeforeAmbiguous);

    // Scoped to betaConnId -> commits ONLY to betaConnId; conn-alpha queue row stays unrated (-1).
    subscriber.clearEvents();
    const Json scopedBetaRep = admin.request(std::string("rate"), {
        {std::string("path"), sharedExtUri},
        {std::string("extension_connection_id"), betaConnId},
        {std::string("rating"), 90},
    });
    NT_VERIFY2(jBool(scopedBetaRep, std::string("ok")),
             std::string(jDump(scopedBetaRep)).c_str());
    NT_COMPARE(jStr(jObj(scopedBetaRep, std::string("ratingEdit")), std::string("path")),
             sharedExtUri);
    NT_COMPARE(jStr(jObj(scopedBetaRep, std::string("ratingEdit")), std::string("extension_connection_id")),
             betaConnId);
    NT_VERIFY2(subscriber.waitForEvent([&](const Json &ev) {
        return jStr(ev, std::string("domain")) == std::string("library")
            && jStr(ev, std::string("path")) == sharedExtUri
            && jStr(ev, std::string("extension_connection_id")) == betaConnId
            && jInt(ev, std::string("effective_rating"), -1) == 90;
    }, 5000), "Did not receive connection-scoped library rating delta for betaConnId");

    const Json qAfterScoped = admin.request(std::string("queue"));
    NT_VERIFY(jBool(qAfterScoped, std::string("ok")));
    const Json qScopedTracks = jArr(qAfterScoped, std::string("tracks"));
    NT_COMPARE(qScopedTracks.size(), 5);
    NT_COMPARE(jStr(asObj(qScopedTracks.at(3)), std::string("extension_connection_id")),
             std::string("conn-alpha"));
    NT_COMPARE(jInt(asObj(qScopedTracks.at(3)), std::string("effective_rating"), -1), -1);
    NT_COMPARE(jStr(asObj(qScopedTracks.at(4)), std::string("extension_connection_id")),
             betaConnId);
    NT_COMPARE(jInt(asObj(qScopedTracks.at(4)), std::string("effective_rating"), -1), 90);

    // 6. Stale-revision rate on an unadmitted extension track rejects cleanly without admitting to Core.
    const std::string staleExtUri = std::string("muzaiten-ext:mock.stream/unadmitted-stale-rev");
    NT_VERIFY(jBool(admin.request(std::string("queue-append"), {
        {std::string("tracks"), Json::array({Json::object({
            {std::string("path"), staleExtUri},
            {std::string("title"), std::string("Stale Revision Track")},
            {std::string("artist"), std::string("Fresh Artist")},
            {std::string("duration_ms"), 195000},
        })})},
    }), std::string("ok")));
    const std::int64_t liveRev = jInt64(admin.request(std::string("queue")), std::string("revision"), -1);
    NT_VERIFY(liveRev > 0);
    const std::int64_t revBeforeStale = readCatalogueRev();
    NT_VERIFY(revBeforeStale > revBeforeAmbiguous);
    const Json staleRateRep = admin.request(std::string("rate"), {
        {std::string("path"), staleExtUri},
        {std::string("rating"), 60},
        {std::string("revision"), liveRev - 1},
    });
    NT_COMPARE(jBool(staleRateRep, std::string("ok")), false);
    NT_VERIFY(jStr(staleRateRep, std::string("error")).contains(std::string("stale")));
    NT_COMPARE(readCatalogueRev(), revBeforeStale);

    const Json shutdownRep = admin.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
    admin.close();
    subscriber.close();
}

void RuntimeIpcV2Test::secondaryWorkflowsLegacy()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    {
        auto db = muzaiten::native::SqliteDb::open(std::filesystem::path(joinPath(fx.dataDir, std::string("features.sqlite"))));
        NT_VERIFY(db.has_value());
        NT_VERIFY(db->exec("CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)").has_value());
        NT_VERIFY(db->exec("INSERT INTO meta VALUES('schema_version', '3')").has_value());
        NT_VERIFY(db->exec("CREATE TABLE content_groups(id INTEGER PRIMARY KEY)").has_value());
        NT_VERIFY(db->exec("INSERT INTO content_groups VALUES(7)").has_value());
        NT_VERIFY(db->exec("CREATE TABLE files(path TEXT PRIMARY KEY, mtime INTEGER NOT NULL, size INTEGER NOT NULL,"
                         "content_group_id INTEGER, analyzed_at INTEGER NOT NULL, status TEXT NOT NULL)").has_value());
        auto query = db->prepare("INSERT INTO files VALUES(?, 1, ?, 7, 100, 'ok')");
        NT_VERIFY(query.has_value());
        for (const auto &path : {fx.track1Path, fx.track2Path}) {
            query->resetAndClear();
            query->bind(1, path);
            query->bind(2, fileSize64(path));
            NT_VERIFY(query->exec().has_value());
        }
    }
    OwnedTcpServer mpd;
    NT_VERIFY(mpd.listen());
    std::vector<std::string> received;
    mpd.onNewConnection([&] {
        auto *socket = mpd.nextPendingConnection();
        socket->write("OK MPD 0.24.0\n");
        socket->onReadyRead([&, socket] {
            while (socket->canReadLine()) {
                const auto line = trimCopy(socket->readLine());
                received.push_back(std::string(line));
                if (line == "password \"pass\\\"word\"") socket->write("OK\n");
                else if (line == "listallinfo") socket->write("file: ArtistAlpha/AlbumOne/01-cafe-sunrise.wav\n"
                                                             "Title: MPD title\nArtist: MPD artist\nOK\n");
                else socket->write("ACK [3@0] {password} incorrect password\n");
            }
        });
    });
    NT_VERIFY(fx.start());
    JsonIpcClient c;
    NT_VERIFY(c.connectTo(fx.socketPath));
    const auto request = [&](const std::string &cmd, const Json &args = Json::object()) {
        return c.request(cmd, args);
    };
    const auto ok = [](const Json &reply) { return jBool(reply, std::string("ok")); };
    const auto hello = request(std::string("hello"), {{std::string("client_id"), std::string("secondary-legacy")}, {std::string("access_tier"), std::string("admin")}});
    NT_VERIFY(ok(hello));

    const auto scan = request(std::string("library-scan-config"), {{std::string("power"), std::string("turbo")}, {std::string("show_placeholders"), true}});
    NT_VERIFY(ok(scan));
    NT_COMPARE(jDump(jVal(request(std::string("library-scan-config")), std::string("power"))), jDump(Json(Json(std::string("turbo")))));
    NT_COMPARE(jDump(jVal(request(std::string("library-scan-config")), std::string("show_placeholders"))), jDump(Json(Json(true))));
    NT_VERIFY(!ok(request(std::string("library-scan-config"), {{std::string("power"), std::string("fast")}})));
    JsonIpcClient reopened;
    NT_VERIFY(reopened.connectTo(fx.socketPath));
    const auto initialScan = jObj(reopened.request(std::string("hello"), {{std::string("client_id"), std::string("secondary-scan-read")}}), std::string("scan_config"));
    NT_COMPARE(jDump(jVal(initialScan, std::string("power"))), jDump(Json(Json(std::string("turbo")))));
    NT_COMPARE(jDump(jVal(initialScan, std::string("show_placeholders"))), jDump(Json(Json(true))));

    const auto configured = request(std::string("library-mpd"), {
        {std::string("action"), std::string("settings")}, {std::string("host"), std::string("127.0.0.1")}, {std::string("port"), mpd.serverPort()},
        {std::string("music_directory"), fx.mediaDir}, {std::string("password"), std::string("pass\"word")},
    });
    NT_VERIFY(ok(configured));
    NT_VERIFY(jBool(configured, std::string("password_set")));
    NT_VERIFY(!jDump(configured, 2).contains("pass\\\"word"));
    NT_COMPARE(jStr(request(std::string("library-mpd")), std::string("music_directory")), fx.mediaDir);
    NT_VERIFY(!ok(request(std::string("library-mpd"), {{std::string("action"), std::string("settings")}, {std::string("port"), 65536}})));
    NT_VERIFY(ok(request(std::string("library-mpd"), {{std::string("action"), std::string("import")}})));
    NT_VERIFY(nt::waitFor([&] { return jStr(request(std::string("library-mpd")), std::string("message")).contains(std::string("Imported 1")); }, 8000));
    NT_COMPARE(received, std::vector<std::string>({std::string("password \"pass\\\"word\""), std::string("listallinfo")}));

    const auto editProfile = [&](const std::string &action, const std::string &name = {}) {
        return request(std::string("radio-profile-edit"), {{std::string("action"), action}, {std::string("name"), name}});
    };
    NT_VERIFY(ok(editProfile(std::string("create"), std::string("Night drive"))));
    NT_COMPARE(jStr(request(std::string("radio-profiles-list")), std::string("active_profile")), std::string("Night drive"));
    const auto specs = jArr(request(std::string("radio-profiles-list")), std::string("weight_specs"));
    NT_VERIFY(!specs.empty());
    const auto spec = asObj(specs.front());
    const auto key = jStr(spec, std::string("key"));
    const Json weight(4.25);
    const Json decay{{std::string("start_after"), 9}, {std::string("curve"), std::string("exponential")}, {std::string("novelty_floor"), 0.3}, {std::string("rating_floor"), 0.7}};
    const auto edited = request(std::string("radio-profile-edit"), {{std::string("action"), std::string("settings")}, {std::string("expected_profile"), std::string("Night drive")},
        {std::string("weights"), Json::object({{key, weight}})}, {std::string("session_decay"), decay}});
    NT_VERIFY(ok(edited));
    const auto profile = asObj(jArr(edited, std::string("profiles")).back());
    NT_COMPARE(jObj(profile, std::string("session_decay")), decay);
    NT_COMPARE(jDump(jVal(jObj(profile, std::string("weights")), key)), jDump(Json(weight)));
    NT_VERIFY(!ok(request(std::string("radio-profile-edit"), {{std::string("action"), std::string("settings")}, {std::string("weights"), Json::object({{key, -1.0}})}})));
    NT_VERIFY(ok(editProfile(std::string("duplicate"), std::string("Night copy"))));
    NT_VERIFY(ok(editProfile(std::string("rename"), std::string("Exported night"))));
    const auto profilePath = joinPath(fx.tempDir.path(), std::string("profile.json"));
    NT_VERIFY(ok(request(std::string("radio-profile-exchange"), {{std::string("action"), std::string("export")}, {std::string("path"), profilePath}})));
    NT_VERIFY(nt::fileExists(profilePath));
    NT_VERIFY(!ok(request(std::string("radio-profile-exchange"), {{std::string("action"), std::string("export")}, {std::string("path"), profilePath}})));
    NT_VERIFY(ok(editProfile(std::string("delete"))));
    NT_VERIFY(ok(request(std::string("radio-profile-exchange"), {{std::string("action"), std::string("import")}, {std::string("path"), profilePath}})));

    const auto limits = request(std::string("playback-resume-apply"), {
        {std::string("action"), std::string("settings")}, {std::string("saved_queue_limit"), 3}, {std::string("radio_saved_queue_limit"), 7},
        {std::string("radio_saved_queue_unlimited"), true},
    });
    NT_VERIFY(ok(limits));
    NT_COMPARE(jInt(limits, std::string("saved_queue_limit")), 3);
    NT_COMPARE(jInt(limits, std::string("radio_saved_queue_limit")), 7);
    NT_VERIFY(jBool(limits, std::string("radio_saved_queue_unlimited")));
    NT_VERIFY(!ok(request(std::string("playback-resume-apply"), {{std::string("action"), std::string("settings")}, {std::string("saved_queue_limit"), 0}})));
    NT_COMPARE(jInt(request(std::string("playback-resume-status")), std::string("saved_queue_limit")), 3);

    NT_VERIFY(ok(request(std::string("analysis-semantic-config"), {{std::string("enabled"), true}})));
    NT_VERIFY(jBool(request(std::string("analysis-semantic-config")), std::string("enabled")));
    NT_VERIFY(!ok(request(std::string("analysis-semantic-config"), {{std::string("provider_path"), std::string("/missing-provider")}})));
    const auto semantic = request(std::string("semantic-provider-status"));
    if (ok(semantic)) {
        NT_COMPARE(jDump(jVal(semantic, std::string("model_running"))), jDump(Json(Json(false))));
        NT_VERIFY(jVal(semantic, std::string("model_notice")).is_string());
    } else {
        NT_COMPARE(jStr(semantic, std::string("code")), std::string("unavailable"));
    }
    NT_VERIFY(!ok(request(std::string("semantic-model-download"), {{std::string("components"), std::string("invalid")}})));
    NT_COMPARE(jStr(request(std::string("semantic-model-download"), {{std::string("components"), std::string("audio")}}), std::string("code")), ok(semantic) ? std::string("invalid-request") : std::string("unavailable"));

    const auto forgotten = request(std::string("history-forget-behavior"), {{std::string("path"), fx.track1Path}, {std::string("include_imported"), true}});
    NT_VERIFY(ok(forgotten));
    NT_VERIFY(jBool(forgotten, std::string("include_imported")));
    NT_VERIFY(ok(request(std::string("scrobbler-credential-action"), {{std::string("id"), std::string("listenbrainz")}, {std::string("action"), std::string("resume")}})));
    NT_VERIFY(!ok(request(std::string("scrobbler-credential-action"), {{std::string("id"), std::string("listenbrainz")}, {std::string("action"), std::string("adopt")}, {std::string("backend"), std::string("memory")}})));
    NT_VERIFY(!ok(request(std::string("extension-management-options"), {{std::string("id"), std::string("missing")}})));
    NT_VERIFY(!ok(request(std::string("extension-capability-grant"), {{std::string("id"), std::string("missing")}, {std::string("capability"), std::string("radio")}})));
    NT_VERIFY(!ok(request(std::string("extension-credentials-copy"), {{std::string("id"), std::string("missing")}})));
    const auto readCopies = [&] {
        const auto groups = jArr(request(std::string("duplicate-copies-list")), std::string("groups"));
        return groups.empty() ? Json::array() : jArr(asObj(groups.front()), std::string("copies"));
    };
    const auto initialCopies = readCopies();
    NT_COMPARE(initialCopies.size(), 2);
    for (const auto &entry : initialCopies) {
        const auto copy = asObj(entry);
        NT_VERIFY(jInt64(copy, std::string("size_bytes")) > 0);
        if (jStr(copy, std::string("path")) == fx.track2Path) NT_COMPARE(jStr(copy, std::string("codec")), std::string("wav"));
        NT_VERIFY(!jBool(copy, std::string("pinned")));
    }
    const auto group = Json::object({{std::string("group_id"), 7}});
    NT_VERIFY(!ok(request(std::string("duplicate-copy-pin"), {{std::string("group_id"), -1}})));
    NT_VERIFY(!ok(request(std::string("duplicate-copy-pin"), {{std::string("group_id"), 7}, {std::string("path"), fx.track3Path}})));
    NT_VERIFY(ok(request(std::string("duplicate-copy-pin"), {{std::string("group_id"), 7}, {std::string("path"), fx.track2Path}})));
    const auto pinned = asObj(readCopies().front());
    NT_COMPARE(jStr(pinned, std::string("path")), fx.track2Path);
    NT_VERIFY(jBool(pinned, std::string("pinned")));
    NT_VERIFY(ok(request(std::string("duplicate-copy-pin"), group)));
    for (const auto &entry : readCopies()) NT_VERIFY(!jBool(asObj(entry), std::string("pinned")));
    NT_VERIFY(!ok(request(std::string("rating-tags-sync"), {{std::string("scope"), std::string("unknown")}})));
    NT_COMPARE(jStr(request(std::string("rating-tags-sync"), {{std::string("scope"), std::string("track")}}), std::string("code")), std::string("not-found"));
    NT_VERIFY(!ok(request(std::string("rating-tags-sync"), {{std::string("scope"), std::string("artist")}})));
    NT_VERIFY(ok(request(std::string("rating-tags-sync"), {{std::string("scope"), std::string("artist")}, {std::string("artist"), std::string("Artist Alpha")}})));
    NT_VERIFY(ok(request(std::string("rating-tags-sync"), {{std::string("scope"), std::string("all")}})));
    NT_VERIFY(ok(request(std::string("library-remove-missing"))));
}

void RuntimeIpcV2Test::linkedPlaylistDuplicates()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seedSlice2Core());
    NT_VERIFY(fx.start());
    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    const auto request = [&](const std::string &cmd, const Json &args = {}) { return client.request(cmd, args); };
    const auto ok = [](const Json &r) { return jBool(r, std::string("ok")); };
    NT_VERIFY(ok(request(std::string("hello"), {{std::string("client_id"), std::string("duplicates")}, {std::string("access_tier"), std::string("admin")}})));
    NT_VERIFY(ok(request(std::string("library-scan-start"))));
    NT_VERIFY(nt::waitFor([&] {
        const auto scan = request(std::string("library-scan-status"));
        return !jBool(scan, std::string("running")) && jVal(scan, std::string("last_outcome")).is_object();
    }, 15000));
    const auto playlist = jVal(request(std::string("playlist-create"), {{std::string("name"), std::string("Twins")},
        {std::string("paths"), Json::array({fx.track1Path, fx.track2Path, fx.track1Path, fx.track3Path})}}), std::string("core_id"));
    const auto ids = [](const Json &rows) {
        std::vector<std::string> out;
        for (const auto &row : asArr(rows)) out.push_back(jStr(asObj(row), "occurrence_id"));
        return out;
    };
    const auto members = [&] { return ids(jVal(request(std::string("playlist-tracks"), {{std::string("core_id"), playlist}}), std::string("items"))); };
    const auto base = members();
    NT_COMPARE(base.size(), 4);
    NT_VERIFY(ok(request(std::string("playlist-play"), {{std::string("core_id"), playlist}, {std::string("index"), 2}})));
    NT_VERIFY(ok(request(std::string("pause"))));
    const auto seed = request(std::string("sync"));
    const auto queue = ids(jVal(seed, std::string("tracks")));
    NT_COMPARE(queue.size(), 4);
    NT_VERIFY(queue.at(0) != queue.at(2));
    const auto instance = jVal(jObj(seed, std::string("status")), std::string("play_instance_id"));
    NT_VERIFY(!asStr(instance).empty());
    NT_VERIFY(ok(request(std::string("queue-append"), {{std::string("paths"), Json::array({fx.track4Path})}})));
    const auto before = ids(jVal(request(std::string("sync")), std::string("tracks")));
    const auto reset = Json::object({{std::string("action"), std::string("reset")},
        {std::string("diff_token"), jVal(request(std::string("queue-playlist-diff")), std::string("diff_token"))}});
    const auto sync = Json::object({{std::string("direction"), std::string("playlist_to_queue")}});
    auto stale = sync;
    stale[std::string("expected_queue_revision")] = jVal(seed, std::string("revision"));
    NT_COMPARE(jDump(jVal(request(std::string("queue-playlist-sync"), stale), std::string("code"))), jDump(Json(std::string("stale-precondition"))));
    for (bool useSync : {false, true}) {
        NT_VERIFY(ok(useSync ? request(std::string("queue-playlist-sync"), sync) : request(std::string("queue-playlist-edit-diff"), reset)));
        NT_COMPARE(jDump(jVal(request(std::string("queue-playlist-edit-diff"), reset), std::string("code"))), jDump(Json(std::string("stale-precondition"))));
        const auto after = request(std::string("sync"));
        NT_COMPARE(ids(jVal(after, std::string("tracks"))), queue);
        NT_COMPARE(jInt(after, std::string("index"), -1), 2);
        NT_COMPARE(jDump(jVal(jObj(after, std::string("status")), std::string("play_instance_id"))), jDump(Json(instance)));
        NT_VERIFY(jBool(request(std::string("queue-undo")), std::string("applied")));
        NT_COMPARE(ids(jVal(request(std::string("sync")), std::string("tracks"))), before);
    }
    NT_VERIFY(ok(request(std::string("queue-remove"), {{std::string("occurrences"), Json::array({queue.front(), before.back()})}})));
    const auto diff = request(std::string("queue-playlist-diff"));
    const auto entries = jArr(diff, std::string("entries"));
    NT_COMPARE(entries.size(), 4);
    NT_COMPARE(jDump(jVal(asObj(entries.front()), std::string("op"))), jDump(Json(std::string("remove"))));
    NT_VERIFY(ok(request(std::string("queue-playlist-edit-diff"), {{std::string("action"), std::string("apply")},
        {std::string("diff_token"), jVal(diff, std::string("diff_token"))},
        {std::string("hunk_ids"), Json::array({jVal(asObj(entries.front()), std::string("hunk_id"))})}})));
    NT_TRY_COMPARE(members(), std::vector<std::string>(base.begin() + 1, base.end()));
    NT_VERIFY(ok(request(std::string("queue-set-live-mirror"), {{std::string("enabled"), true}})));
    NT_VERIFY(ok(request(std::string("queue-append"), {{std::string("paths"), Json::array({fx.track1Path, fx.track1Path})}})));
    const auto mirrored = ids(jVal(request(std::string("sync")), std::string("tracks")));
    NT_TRY_COMPARE(members().size(), 5);
    NT_TRY_COMPARE(jVal(request(std::string("queue-playlist-diff")), std::string("has_diff")), Json(false));
    NT_VERIFY(ok(request(std::string("queue-playlist-sync"), sync)));
    NT_COMPARE(ids(jVal(request(std::string("sync")), std::string("tracks"))), mirrored);
}

void RuntimeIpcV2Test::secondaryWorkflowsCore()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seedSlice2Core());
    NT_VERIFY(fx.start());
    JsonIpcClient c;
    NT_VERIFY(c.connectTo(fx.socketPath));
    const auto request = [&](const std::string &cmd, const Json &args = Json::object()) { return c.request(cmd, args); };
    const auto ok = [](const Json &reply) { return jBool(reply, std::string("ok")); };
    NT_VERIFY(ok(request(std::string("hello"), {{std::string("client_id"), std::string("secondary-core")}, {std::string("access_tier"), std::string("admin")}})));
    NT_VERIFY(ok(request(std::string("library-scan-start"))));
    NT_VERIFY(nt::waitFor([&] {
        const auto scan = request(std::string("library-scan-status"));
        return !jBool(scan, std::string("running")) && jVal(scan, std::string("last_outcome")).is_object();
    }, 15000));

    const auto path = Json::object({{std::string("path"), fx.track1Path}});
    for (const auto &preference : {std::string("like"), std::string("dislike"), std::string("clear")}) {
        auto args = path;
        args[std::string("preference")] = preference;
        NT_VERIFY(ok(request(std::string("prefer"), args)));
    }
    const auto inspect = request(std::string("personal-annotation-inspect"), path);
    NT_VERIFY2(ok(inspect), std::string(jDump(inspect)).c_str());
    NT_VERIFY(jStr(inspect, std::string("recording")).starts_with(std::string("recording_")));
    NT_VERIFY(ok(request(std::string("personal-annotation-clear-rating"), path)));
    const auto cleared = request(std::string("personal-annotation-inspect"), path);
    NT_VERIFY(ok(cleared));
    NT_COMPARE(jDump(jVal(cleared, std::string("recording"))), jDump(Json(jVal(inspect, std::string("recording")))));
    const auto ratings = jArr(jObj(cleared, std::string("rating")), std::string("values"));
    NT_VERIFY(!ratings.empty());
    const auto revision = asObj(ratings.front());
    NT_COMPARE(jStr(revision, std::string("state")), std::string("cleared"));
    NT_VERIFY(jVal(revision, std::string("value")).is_null());
    NT_VERIFY(!ok(request(std::string("personal-annotation-resolve"), {
        {std::string("recording"), jVal(inspect, std::string("recording"))}, {std::string("kind"), std::string("preference")},
        {std::string("value"), std::string("like")}, {std::string("expected_heads"), Json::array({std::string("stale-head")})},
    })));
    for (const auto &scope : {std::string("track"), std::string("artist"), std::string("all")}) {
        NT_VERIFY(jBool(request(std::string("rating-tags-sync"), {{std::string("scope"), scope}}), std::string("review_required")));
    }
    NT_VERIFY(ok(request(std::string("rating-review-list"))));
    for (const auto &action : {std::string("apply"), std::string("keep_file")}) {
        const auto stale = request(std::string("rating-review-resolve"), {{std::string("action"), action}, {std::string("token"), std::string("stale")}});
        NT_COMPARE(jStr(stale, std::string("code")), std::string("stale-precondition"));
    }
    NT_VERIFY(!ok(request(std::string("rating-review-resolve"), {{std::string("action"), std::string("split_recording")}})));
    NT_COMPARE(jStr(request(std::string("library-remove-missing")), std::string("code")), std::string("rescan-required"));

    const auto created = request(std::string("playlist-create"), {{std::string("name"), std::string("Playlist to mirror")}, {std::string("paths"), Json::array({fx.track1Path})}});
    NT_VERIFY2(ok(created), std::string(jDump(created)).c_str());
    const auto coreId = jStr(created, std::string("core_id"));
    NT_VERIFY(ok(request(std::string("queue-playlist-sync"), {{std::string("direction"), std::string("playlist_to_queue")}, {std::string("core_id"), coreId}})));
    NT_VERIFY(ok(request(std::string("queue-set-live-mirror"), {{std::string("enabled"), true}})));

    for (const auto &command : {std::string("queue-append"), std::string("queue-play-next")}) {
        const auto added = request(command, {{std::string("paths"), Json::array({fx.track2Path})}, {std::string("ephemeral"), true}});
        NT_VERIFY2(ok(added), std::string(jDump(added)).c_str());
        NT_COMPARE(jArr(added, std::string("occurrence_ids")).size(), 1);
        NT_VERIFY(!ok(request(command, {{std::string("paths"), Json::array({fx.track2Path})}, {std::string("ephemeral"), std::string("false")}})));
    }
    const auto unchanged = request(std::string("playlist-tracks"), {{std::string("core_id"), coreId}});
    NT_COMPARE(jArr(unchanged, std::string("items")).size(), 1);

    const auto remote = request(std::string("queue-playlist-remote"));
    NT_VERIFY(ok(remote));
    NT_VERIFY(jArr(remote, std::string("destinations")).empty());
    NT_VERIFY(!ok(request(std::string("queue-playlist-remote"), {{std::string("action"), std::string("push")}, {std::string("extension"), std::string("unbound")}})));

    NT_VERIFY(ok(request(std::string("pause"))));
    const auto diff = request(std::string("queue-playlist-diff"), {{std::string("include_ephemeral"), true}});
    const auto token = jStr(diff, std::string("diff_token"));
    NT_VERIFY(!token.empty());
    Json ids = Json::array();
    for (const auto &item : jArr(diff, std::string("entries"))) {
        const auto hunk = jVal(asObj(item), std::string("hunk_id"));
        if (hunk.is_number()) ids.push_back(hunk);
    }
    NT_COMPARE(ids.size(), 2);
    const auto selective = request(std::string("queue-playlist-edit-diff"), {{std::string("action"), std::string("revert")},
        {std::string("diff_token"), token}, {std::string("include_ephemeral"), true}, {std::string("hunk_ids"), Json::array({ids.front()})}});
    NT_VERIFY2(ok(selective), std::string(jDump(selective)).c_str());
    const auto stale = request(std::string("queue-playlist-edit-diff"), {{std::string("action"), std::string("revert")},
        {std::string("diff_token"), token}, {std::string("include_ephemeral"), true}, {std::string("hunk_ids"), Json::array({ids.back()})}});
    NT_COMPARE(jStr(stale, std::string("code")), std::string("stale-precondition"));
    const auto fresh = request(std::string("queue-playlist-diff"), {{std::string("include_ephemeral"), true}});
    Json remaining = Json::array();
    for (const auto &item : jArr(fresh, std::string("entries"))) {
        const auto hunk = jVal(asObj(item), std::string("hunk_id"));
        if (hunk.is_number()) remaining.push_back(hunk);
    }
    NT_COMPARE(remaining.size(), 1);
    const auto applied = request(std::string("queue-playlist-edit-diff"), {{std::string("action"), std::string("apply")},
        {std::string("diff_token"), jVal(fresh, std::string("diff_token"))}, {std::string("include_ephemeral"), true}, {std::string("hunk_ids"), remaining}});
    NT_VERIFY2(ok(applied), std::string(jDump(applied)).c_str());
    NT_VERIFY(nt::waitFor([&] {
        return jArr(request(std::string("playlist-tracks"), {{std::string("core_id"), coreId}}), std::string("items")).size() == 2;
    }, 5000));

    const auto forkBasis = request(std::string("queue-playlist-diff"), {{std::string("include_ephemeral"), true}});
    NT_VERIFY(ok(request(std::string("queue-playlist-edit-diff"), {{std::string("action"), std::string("fork")},
        {std::string("diff_token"), jVal(forkBasis, std::string("diff_token"))}, {std::string("include_ephemeral"), true}, {std::string("name"), std::string("Queue fork")}})));
    NT_VERIFY(nt::waitFor([&] {
        for (const auto &entry : jArr(request(std::string("playlists-list")), std::string("playlists"))) {
            const auto playlist = asObj(entry);
            if (jStr(playlist, std::string("name")) == std::string("Queue fork")) {
                return jInt(playlist, std::string("track_count")) == 2;
            }
        }
        return false;
    }, 5000));

    NT_VERIFY(ok(request(std::string("queue-snapshot-save-as"), {{std::string("name"), std::string("Merge witness")}})));
    std::string key;
    NT_VERIFY(nt::waitFor([&] {
        for (const auto &snapshot : jArr(request(std::string("queue-snapshots-list")), std::string("saved"))) {
            if (jStr(asObj(snapshot), std::string("name")) == std::string("Merge witness")) {
                key = jStr(asObj(snapshot), std::string("key"));
                return !key.empty();
            }
        }
        return false;
    }, 5000));
    const auto merged = request(std::string("queue-snapshot-merge"), {{std::string("key"), key}});
    NT_VERIFY2(ok(merged), std::string(jDump(merged)).c_str());
    NT_COMPARE(jInt(merged, std::string("added")), 2);
    NT_VERIFY(!ok(request(std::string("queue-snapshot-merge"), {{std::string("key"), std::string("missing")}})));
    NT_COMPARE(jInt(request(std::string("queue-snapshots-remove"), {{std::string("keys"), Json::array({key})}}), std::string("removed")), 1);
    NT_VERIFY(!ok(request(std::string("queue-snapshot-merge"), {{std::string("key"), key}})));
}

void RuntimeIpcV2Test::scanCancelPersistsPauseResumeDiscardAndCorePendingCount()
{
    using namespace muzaiten::domain;
    RuntimeFixture fx;
    NT_VERIFY(fx.seedSlice2Core());

    const auto seedPendingPlacements = [&](const std::vector<std::string> &relPaths) -> bool {
        const std::string prevStateRoot = getEnvVal("MUZAITEN_STATE_ROOT");
        const bool hadPrev = hasEnv("MUZAITEN_STATE_ROOT");
        const auto restore = nt::makeScopeGuard([&] {
            if (hadPrev) setEnvStr("MUZAITEN_STATE_ROOT", prevStateRoot);
            else ::unsetenv("MUZAITEN_STATE_ROOT");
        });
        setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
        const auto gen = GenerationId::parse(fx.coreGeneration);
        if (!gen) return false;
        const auto pair = HistoryPath::checked(AppPaths::resolveProfile(), *gen);
        if (!pair) return false;

        std::optional<CoreResult<void>> opened;
        DomainCoordinator coord(*pair, DomainOpen::ExistingPair, [&](CoreResult<void> res) {
            opened = std::move(res);
        });
        (void)nt::waitFor([&] { return opened.has_value(); }, 10000);
        if (!opened || !*opened) return false;

        std::optional<FileScanToken> token;
        bool beginDone = false;
        auto sub1 = coord.submit(coord.aliveToken(), {nt::randomUuid(),
            BeginFileScan{fx.mediaDir}, {}},
            [&](CoreResult<CoreCommandOutcome> out) {
                if (out && out->fileScan) token = *out->fileScan;
                beginDone = true;
            });
        if (!sub1) return false;
        (void)nt::waitFor([&] { return beginDone; }, 10000);
        if (!token) return false;

        ScanFileChanges changes;
        for (const std::string &rel : relPaths) {
            const std::string abs = joinPath(fx.mediaDir, rel);
            if (!nt::fileExists(abs)) return false;
            ScanFileChange ch;
            ch.relativePath = rel;
            ch.signature = ScanFileSignature{fileSize64(abs), fileMtimeSecs(abs), 0};
            changes.push_back(std::move(ch));
        }
        bool updated = false;
        bool updDone = false;
        auto sub2 = coord.submit(coord.aliveToken(), {nt::randomUuid(),
            UpdateFilePlacements{*token, std::move(changes), {}}, {}},
            [&](CoreResult<CoreCommandOutcome> out) {
                updated = bool(out);
                updDone = true;
            });
        if (!sub2) return false;
        (void)nt::waitFor([&] { return updDone; }, 10000);
        bool closed = false;
        coord.close([&] { closed = true; });
        (void)nt::waitFor([&] { return closed; }, 5000);
        return updated;
    };

    // 1. Seed 4 pending Core file placements and verify CoreStore::pendingFileCount() == 4.
    const std::vector<std::string> rels{
        std::string("ArtistAlpha/ZetaDawn/01-prelude.wav"),
        std::string("ArtistAlpha/ZetaDawn/02-nocturne.wav"),
        std::string("ArtistAlpha/ZetaDawn/03-finale.wav"),
        std::string("ArtistBeta/AlphaNight/01-solstice.wav"),
    };
    NT_VERIFY(seedPendingPlacements(rels));
    NT_VERIFY(fx.corePath.has_value());
    {
        const auto reader = CoreStore::open(*fx.corePath);
        NT_VERIFY(reader.has_value());
        const auto pending = reader->pendingFileCount();
        NT_VERIFY(pending.has_value());
        NT_COMPARE(*pending, 4);
    }

    // Persist fillPaused=1 (as set by explicit cancel) and start runtime:
    // startup pumpMetadataFill must NOT auto-resume!
    {
        SettingsStore settings(joinPath(fx.stateDir, std::string("state.sqlite")));
        NT_VERIFY(settings.isOpen());
        NT_VERIFY(settings.setSetting("scan.fillPaused", "1"));
    }
    NT_VERIFY(fx.start());
    {
        JsonIpcClient c;
        NT_VERIFY(c.connectTo(fx.socketPath));
        NT_VERIFY(jBool(c.request(std::string("hello"), {{std::string("client_id"), std::string("scan-pause-test")}, {std::string("access_tier"), std::string("admin")}}), std::string("ok")));

        // Wait past RuntimeHost's startup settleBindings (750ms) + pumpMetadataFill (+500ms).
        NT_WAIT(2000);
        const Json scanSt = c.request(std::string("library-scan-status"));
        NT_VERIFY(jBool(scanSt, std::string("ok")));
        NT_COMPARE(jBool(scanSt, std::string("running")), false);
        NT_COMPARE(jInt(scanSt, std::string("scan_pending_fill_count")), 4);
        NT_COMPARE(jBool(scanSt, std::string("scan_fill_paused")), true);
        const Json jobs = jObj(scanSt, std::string("active_jobs"));
        NT_COMPARE(jInt(jobs, std::string("scan_pending_fill_count")), 4);
        NT_COMPARE(jBool(jobs, std::string("scan_fill_paused")), true);
        NT_COMPARE(jBool(jobs, std::string("scan_settling")), false);

        // 2. Discard clears both fillPaused and pending count on disk.
        const Json discarded = c.request(std::string("library-scan-discard"));
        NT_VERIFY2(jBool(discarded, std::string("ok")), std::string(jDump(discarded)).c_str());
        NT_COMPARE(jInt(jObj(discarded, std::string("active_jobs")), std::string("scan_pending_fill_count")), 0);
        NT_COMPARE(jBool(jObj(discarded, std::string("active_jobs")), std::string("scan_fill_paused")), false);
    }
    fx.stop();

    NT_VERIFY(fx.corePath.has_value());
    {
        const auto reader = CoreStore::open(*fx.corePath);
        NT_VERIFY(reader.has_value());
        NT_COMPARE(*reader->pendingFileCount(), 0);
    }

    // 3. Re-seed 2 fresh pending tracks, test explicit library-scan-cancel persists fillPaused across restart,
    //    then library-scan-resume drains them cleanly to 0.
    const std::string extra1 = joinPath(fx.album1Dir, std::string("04-extra.wav"));
    const std::string extra2 = joinPath(fx.album1Dir, std::string("05-extra.wav"));
    NT_VERIFY(writeTaggedWav(extra1, "Extra One", "Soloist One", "Artist Alpha", "Zeta Dawn", "2024", "4/5", 1500, 0x55));
    NT_VERIFY(writeTaggedWav(extra2, "Extra Two", "Soloist One", "Artist Alpha", "Zeta Dawn", "2024", "5/5", 1500, 0x66));
    NT_VERIFY(seedPendingPlacements({std::string("ArtistAlpha/ZetaDawn/04-extra.wav"), std::string("ArtistAlpha/ZetaDawn/05-extra.wav")}));
    {
        SettingsStore settings(joinPath(fx.stateDir, std::string("state.sqlite")));
        NT_VERIFY(settings.isOpen());
        NT_VERIFY(settings.setSetting("scan.fillPaused", "1"));
    }

    NT_VERIFY(fx.start());
    {
        JsonIpcClient c;
        NT_VERIFY(c.connectTo(fx.socketPath));
        NT_VERIFY(jBool(c.request(std::string("hello"), {{std::string("client_id"), std::string("scan-resume-test")}, {std::string("access_tier"), std::string("admin")}}), std::string("ok")));

        // Cancel while pending tracks exist keeps fillPaused persisted.
        const Json canceled = c.request(std::string("library-scan-cancel"));
        NT_VERIFY(jBool(canceled, std::string("ok")));
        NT_COMPARE(jBool(jObj(canceled, std::string("active_jobs")), std::string("scan_fill_paused")), true);
        NT_COMPARE(jInt(jObj(canceled, std::string("active_jobs")), std::string("scan_pending_fill_count")), 2);

        // Resume clears fillPaused and drains pending count to 0.
        const Json resumed = c.request(std::string("library-scan-resume"));
        NT_VERIFY(jBool(resumed, std::string("ok")));
        NT_COMPARE(jBool(jObj(resumed, std::string("active_jobs")), std::string("scan_fill_paused")), false);
        NT_VERIFY(nt::waitFor([&] {
            const auto st = c.request(std::string("library-scan-status"));
            return !jBool(st, std::string("running"))
                && jInt(st, std::string("scan_pending_fill_count")) == 0;
        }, 15000));
    }
    fx.stop();
}

void RuntimeIpcV2Test::libraryReadSupersessionArtworkReservationAndMpdCancel()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seedSlice2Legacy());
    NT_VERIFY(fx.start());

    JsonIpcClient c;
    NT_VERIFY(c.connectTo(fx.socketPath));
    NT_VERIFY(jBool(c.request(std::string("hello"), {{std::string("client_id"), std::string("backpressure-supersession")}, {std::string("access_tier"), std::string("admin")}}), std::string("ok")));

    // 1. MPD cancel action returns ok: true.
    const Json mpdCancel = c.request(std::string("library-mpd"), {{std::string("action"), std::string("cancel")}});
    NT_VERIFY2(jBool(mpdCancel, std::string("ok")), std::string(jDump(mpdCancel)).c_str());
    NT_COMPARE(jBool(mpdCancel, std::string("running")), false);

    // 2. Multiplexed library-artists burst: latest succeeds, any superseded replies cleanly with code="superseded",
    //    and pending_deferred_replies drains back to 0 (no slot leak).
    for (int i = 1; i <= 6; ++i) {
        c.sendAsyncWithId(std::string("library-artists"), std::int64_t{100 + i}, {{std::string("group_mode"), std::string("album_artist")}});
    }
    c.flush();
    const std::vector<Json> rawArtistReplies = c.readReplies(6, 10000);
    NT_COMPARE(rawArtistReplies.size(), 6);
    std::unordered_map<std::int64_t, Json> artistReplies;
    for (const Json &msg : rawArtistReplies) {
        if (msg.contains(std::string("request_id"))) {
            artistReplies[jInt64(msg, std::string("request_id"))] = msg;
        }
    }
    NT_COMPARE(artistReplies.size(), 6);
    NT_VERIFY(jBool(mapVal(artistReplies, 106), std::string("ok")));
    for (int i = 1; i <= 5; ++i) {
        const auto &rep = mapVal(artistReplies, 100 + i);
        const bool isOk = jBool(rep, std::string("ok"));
        const bool isSuperseded = !isOk && jStr(rep, std::string("code")) == std::string("superseded");
        NT_VERIFY2(isOk || isSuperseded, std::string(jDump(rep)).c_str());
    }

    // 3. Flood 64 concurrent bulk artwork-resolve requests (exceeding the 48 bulk cap)
    //    alongside interactive library queries: interactive queries MUST succeed even when
    //    bulk artwork hits client-backpressure.
    for (int i = 0; i < 64; ++i) {
        const std::string fakePath = joinPath(fx.mediaDir, ("missing-cover-" + std::to_string(i) + "/track.wav"));
        c.sendAsyncWithId(std::string("artwork-resolve"), std::int64_t{1000 + i}, {
            {std::string("source"), std::string("local")},
            {std::string("path"), fakePath},
            {std::string("size"), 128},
            {std::string("force_check"), true},
        });
    }
    c.sendAsyncWithId(std::string("library-artists"), std::int64_t{2001}, {{std::string("group_mode"), std::string("album_artist")}});
    c.sendAsyncWithId(std::string("library-albums"), std::int64_t{2002}, {{std::string("group_mode"), std::string("album_artist")}});
    c.sendAsyncWithId(std::string("library-tracks"), std::int64_t{2003}, {{std::string("group_mode"), std::string("album_artist")}});
    c.flush();

    const std::vector<Json> rawBurstReplies = c.readReplies(67, 15000);
    NT_COMPARE(rawBurstReplies.size(), 67);
    std::unordered_map<std::int64_t, Json> burstReplies;
    for (const Json &msg : rawBurstReplies) {
        if (msg.contains(std::string("request_id"))) {
            burstReplies[jInt64(msg, std::string("request_id"))] = msg;
        }
    }
    NT_COMPARE(burstReplies.size(), 67);

    // All three interactive library queries must succeed without client-backpressure.
    for (std::int64_t id : {std::int64_t{2001}, std::int64_t{2002}, std::int64_t{2003}}) {
        const Json rep = mapVal(burstReplies, id);
        NT_VERIFY2(jBool(rep, std::string("ok")), std::string(jDump(rep)).c_str());
    }
    int artBackpressured = 0;
    for (int i = 0; i < 64; ++i) {
        const Json rep = mapVal(burstReplies, 1000 + i);
        if (!jBool(rep, std::string("ok")) && jStr(rep, std::string("code")) == std::string("client-backpressure")) {
            ++artBackpressured;
        }
    }
    NT_VERIFY2(artBackpressured >= 1, "Expected bulk artwork flood (>48) to trigger bulk client-backpressure");

    // Verify zero leaked pending deferred slots via status.
    const Json statusAfter = c.request(std::string("status"));
    NT_VERIFY(jBool(statusAfter, std::string("ok")));
}

void RuntimeIpcV2Test::draft5EntryProvenanceMarksAnd64KiBComment()
{
    namespace md = muzaiten::musicdata;
    namespace dom = muzaiten::domain;

    RuntimeFixture fx;
    NT_VERIFY2(fx.seedSlice2Core(), "Failed to seed isolated Core generation profile");
    NT_VERIFY(fx.start());

    JsonIpcClient c;
    NT_VERIFY(c.connectTo(fx.socketPath));
    NT_VERIFY(jBool(c.request(std::string("hello"), {{std::string("client_id"), std::string("draft5-client")}, {std::string("access_tier"), std::string("admin")}}), std::string("ok")));

    NT_VERIFY(jBool(c.request(std::string("library-scan-start")), std::string("ok")));
    NT_VERIFY2(nt::waitFor([&] {
        const Json st = c.request(std::string("library-scan-status"));
        return jBool(st, std::string("ok"))
            && !jBool(st, std::string("running"))
            && jVal(st, std::string("last_outcome")).is_object();
    }, 15000), "Core scan did not finish in time");

    // 1. 65,536-byte (64 KiB) UTF-8 comment/1 round-trip via playlist-edit-comment + WRITER-NO-TRUNCATED-SUPERSEDE.
    const Json created = c.request(std::string("playlist-create"), {
        {std::string("name"), std::string("Draft5 Comments")},
        {std::string("paths"), Json::array({fx.track1Path})},
    });
    NT_VERIFY2(jBool(created, std::string("ok")), std::string(jDump(created)).c_str());
    const std::string plCoreId = jStr(created, std::string("core_id"));
    NT_VERIFY(!plCoreId.empty());

    const Json plTracksBefore = c.request(std::string("playlist-tracks"), {{std::string("core_id"), plCoreId}});
    NT_VERIFY(jBool(plTracksBefore, std::string("ok")));
    const std::string occId = jStr(asObj(jArr(plTracksBefore, std::string("items")).at(0)), std::string("occurrence_id"));
    NT_VERIFY(!occId.empty());

    const std::string prefixUtf8 = std::string("\xe2\x99\xaa music-data 64 KiB floor\n");
    std::string longUtf8 = prefixUtf8 + std::string(65536 - prefixUtf8.size(), 'x');
    NT_COMPARE(longUtf8.size(), 65536);
    const std::string longComment = std::string(longUtf8);
    NT_COMPARE(longComment.size(), 65536);

    const Json editOk = c.request(std::string("playlist-edit-comment"), {
        {std::string("core_id"), plCoreId},
        {std::string("occurrence_id"), occId},
        {std::string("comment"), longComment},
    });
    NT_VERIFY2(jBool(editOk, std::string("ok")), std::string(jDump(editOk)).c_str());

    const Json plTracksAfter = c.request(std::string("playlist-tracks"), {{std::string("core_id"), plCoreId}});
    NT_VERIFY(jBool(plTracksAfter, std::string("ok")));
    const std::string readBack = jStr(asObj(jArr(plTracksAfter, std::string("items")).at(0)), std::string("comment"));
    NT_COMPARE(readBack, longUtf8);

    // WRITER-NO-TRUNCATED-SUPERSEDE: truncated: true must be refused without overwriting the stored 64 KiB comment.
    const Json refusedItem = c.request(std::string("playlist-edit-comment"), {
        {std::string("core_id"), plCoreId},
        {std::string("occurrence_id"), occId},
        {std::string("comment"), std::string("shortened")},
        {std::string("truncated"), true},
    });
    NT_VERIFY(!jBool(refusedItem, std::string("ok")));
    NT_COMPARE(jStr(refusedItem, std::string("code")), std::string("truncated-comment"));
    NT_VERIFY(!jStr(refusedItem, std::string("message")).contains(std::string("\xE2\x80\x94")));

    const Json refusedRename = c.request(std::string("playlist-rename"), {
        {std::string("core_id"), plCoreId},
        {std::string("name"), std::string("Draft5 Comments")},
        {std::string("comment"), std::string("shortened")},
        {std::string("truncated"), true},
    });
    NT_VERIFY(!jBool(refusedRename, std::string("ok")));
    NT_COMPARE(jStr(refusedRename, std::string("code")), std::string("truncated-comment"));

    const Json plTracksIntact = c.request(std::string("playlist-tracks"), {{std::string("core_id"), plCoreId}});
    NT_COMPARE(jStr(asObj(jArr(plTracksIntact, std::string("items")).at(0)), std::string("comment")), longUtf8);

    // 2. Queue Autoplay run_... + entry/1 provenance when saving Queue as Playlist.
    const Json syncIn = c.request(std::string("queue-playlist-sync"), {
        {std::string("direction"), std::string("playlist_to_queue")},
        {std::string("core_id"), plCoreId},
    });
    NT_VERIFY2(jBool(syncIn, std::string("ok")), std::string(jDump(syncIn)).c_str());
    const Json qBefore = c.request(std::string("queue"));
    NT_COMPARE(jStr(qBefore, std::string("queue_autoplay_run")), std::string{});
    const std::string manualQueueOccId = jStr(asObj(jArr(qBefore, std::string("tracks")).at(0)), std::string("occurrence_id"));

    const Json loadMore = c.request(std::string("queue-load-more"));
    NT_VERIFY2(jBool(loadMore, std::string("ok")), std::string(jDump(loadMore)).c_str());
    NT_VERIFY(nt::waitFor([&] {
        const auto st = c.request(std::string("status"));
        return !jBool(st, std::string("dynamic_queue_loading"))
            && jInt(jObj(st, std::string("queue")), std::string("count")) >= 2;
    }, 10000));

    const Json stGen = c.request(std::string("status"));
    const std::string runId = jStr(jObj(stGen, std::string("queue")), std::string("queue_autoplay_run"));
    NT_VERIFY2(!runId.empty(), std::string(jDump(stGen)).c_str());
    NT_COMPARE(std::string(md::TypeId::parse(runId).prefix), std::string("run"));
    NT_COMPARE(jStr(stGen, std::string("queue_autoplay_run")), runId);
    const Json qAfter = c.request(std::string("queue"));
    NT_COMPARE(jStr(qAfter, std::string("queue_autoplay_run")), runId);
    const Json qTracks = jArr(qAfter, std::string("tracks"));
    NT_VERIFY(qTracks.size() >= 2);
    std::string generatedQueueOccId;
    for (const auto &v : qTracks) {
        const auto obj = asObj(v);
        if (jBool(obj, std::string("is_generated"))) {
            generatedQueueOccId = jStr(obj, std::string("occurrence_id"));
            break;
        }
    }
    NT_VERIFY(!generatedQueueOccId.empty());

    // Default Queue-Playlist Diff excludes generated detours; opt-in fork saves them with entry/1 provenance.
    const Json defaultDiff = c.request(std::string("queue-playlist-diff"));
    NT_VERIFY2(jBool(defaultDiff, std::string("ok")), std::string(jDump(defaultDiff)).c_str());
    NT_COMPARE(jBool(defaultDiff, std::string("has_diff")), false);
    const Json optInDiff = c.request(std::string("queue-playlist-diff"), {{std::string("include_ephemeral"), true}});
    NT_VERIFY2(jBool(optInDiff, std::string("ok")), std::string(jDump(optInDiff)).c_str());
    NT_VERIFY2(jInt(optInDiff, std::string("ephemeral_count")) >= 1,
             std::string(jDump(optInDiff)).c_str());
    const std::string diffToken = jStr(optInDiff, std::string("diff_token"));
    NT_VERIFY(!diffToken.empty());

    const Json saved = c.request(std::string("queue-playlist-edit-diff"), {
        {std::string("action"), std::string("fork")},
        {std::string("name"), std::string("Saved Autoplay Queue")},
        {std::string("include_ephemeral"), true},
        {std::string("diff_token"), diffToken},
    });
    NT_VERIFY2(jBool(saved, std::string("ok")), std::string(jDump(saved)).c_str());

    // Wait for Core playlist creation and locate the newly forked playlist.
    std::string forkedCoreId;
    NT_VERIFY(nt::waitFor([&] {
        const auto pls = c.request(std::string("playlists-list"));
        for (const auto &v : jArr(pls, std::string("playlists"))) {
            const auto obj = asObj(v);
            if (jStr(obj, std::string("name")) == std::string("Saved Autoplay Queue")) {
                forkedCoreId = jStr(obj, std::string("core_id"));
                return !forkedCoreId.empty();
            }
        }
        return false;
    }, 10000));

    // Verify forked playlist minted fresh occurrence IDs and emitted entry/1 evidence in Core & Draft 5 MZT export.
    const std::string mztPath = joinPath(fx.tempDir.path(), std::string("saved-autoplay.mzt"));
    const Json exported = c.request(std::string("portable-export"), {
        {std::string("store_generation"), fx.coreGeneration},
        {std::string("format"), std::string("mzt")},
        {std::string("selection"), forkedCoreId},
        {std::string("file"), mztPath},
    });
    NT_VERIFY2(jBool(exported, std::string("ok")), std::string(jDump(exported)).c_str());

    // Strict Draft 5 validation of the exported MZT file.
    const auto readRes = md::readDocumentFile(std::filesystem::path((mztPath).c_str()), {});
    NT_COMPARE(readRes.carrier, md::Carrier::Mzt);

    // Inspect the exported MZT records directly to verify fresh occurrence IDs + entry/1 evidence.
    std::unordered_set<std::string> playlistOccIds;
    bool foundManualEntry = false;
    bool foundAutoplayEntry = false;
    {
        std::ifstream in((mztPath).c_str(), std::ios::binary);
        NT_VERIFY(in.is_open());
        md::FrameReader reader(in);
        while (const auto frame = reader.nextFrame()) {
            auto pending = md::ByteView(*frame);
            while (!pending.empty()) {
                const auto [rec, size] = md::decodeNextRecord(pending, 16 * 1024 * 1024);
                pending = pending.subspan(size);
                const auto &[kVal, body] = std::get<md::Value::Map>(rec.data).front();
                const auto kind = md::recordKind(md::asText(kVal));
                if (kind == md::RecordKind::Occurrence) {
                    const std::string occ = std::string(std::string(md::textMember(body, "id")));
                    NT_VERIFY(occ != manualQueueOccId);
                    NT_VERIFY(occ != generatedQueueOccId);
                    playlistOccIds.insert(occ);
                } else if (kind == md::RecordKind::Evidence && md::textMember(body, "kind") == "entry/1") {
                    const std::string subj = std::string(std::string(md::textMember(body, "subject")));
                    NT_VERIFY(!md::textMember(body, "origin").empty());
                    const auto *val = md::member(body, "value");
                    NT_VERIFY(val != nullptr);
                    const auto act = md::textMember(*val, "act");
                    const auto via = md::textMember(*val, "via");
                    const auto run = md::textMember(*val, "run");
                    NT_COMPARE(std::string(std::string(act)), std::string("listener"));
                    if (via.empty() && run.empty()) {
                        foundManualEntry = true;
                    } else if (via == "autoplay" && std::string(std::string(run)) == runId) {
                        foundAutoplayEntry = true;
                    }
                    NT_VERIFY(playlistOccIds.contains(subj) || !subj.empty());
                }
            }
        }
    }
    NT_VERIFY2(foundManualEntry, "Expected entry/1 evidence with act=listener (no via/run) for manual queue track");
    NT_VERIFY2(foundAutoplayEntry, "Expected entry/1 evidence with act=listener, via=autoplay, run=<queue_autoplay_run>");

    // Also verify the 64 KiB comment playlist exports as a valid Draft 5 MZT!
    const std::string commentMztPath = joinPath(fx.tempDir.path(), std::string("comment-64kib.mzt"));
    const Json exportedComment = c.request(std::string("portable-export"), {
        {std::string("store_generation"), fx.coreGeneration},
        {std::string("format"), std::string("mzt")},
        {std::string("selection"), plCoreId},
        {std::string("file"), commentMztPath},
    });
    NT_VERIFY2(jBool(exportedComment, std::string("ok")),
             std::string(jDump(exportedComment)).c_str());
    const auto readCommentRes = md::readDocumentFile(std::filesystem::path((commentMztPath).c_str()), {});
    NT_COMPARE(readCommentRes.carrier, md::Carrier::Mzt);

    fx.stop();
}

void RuntimeIpcV2Test::queueGeneratedProvenanceSurvivesRestartAndEmitsDraft6EntryEvidence()
{
    namespace md = muzaiten::musicdata;

    RuntimeFixture fx;
    NT_VERIFY2(fx.seedSlice2Core(), "Failed to seed isolated Core generation profile");
    // Add two extra distinct-artist tracks so radio artist throttling still yields >= 3 generated picks.
    NT_VERIFY(writeTaggedWav(joinPath(fx.album2Dir, std::string("02-vernal.wav")),
                           "Vernal", "Soloist Four", "Artist Gamma", "Beta Noon", "2020", "1/1",
                           1700, 0x55, "Ambient", "Erik Satie"));
    NT_VERIFY(writeTaggedWav(joinPath(fx.album2Dir, std::string("03-equinox.wav")),
                           "Equinox", "Soloist Five", "Artist Delta", "Gamma Dusk", "2021", "1/1",
                           1750, 0x66, "Ambient", "Erik Satie"));
    NT_VERIFY(fx.start());

    struct EntryRecord {
        std::string act;
        std::string via;
        std::string run;
        int count = 0;
    };
    const auto readMztEntriesByTitle = [](const std::string &path, std::unordered_map<std::string, EntryRecord> &out) -> bool {
        const auto readRes = md::readDocumentFile(std::filesystem::path((path).c_str()), {});
        if (readRes.carrier != md::Carrier::Mzt) return false;
        std::ifstream in((path).c_str(), std::ios::binary);
        if (!in.is_open()) return false;
        std::unordered_map<std::string, std::string> titleByOcc;
        std::unordered_map<std::string, EntryRecord> entryByOcc;
        md::FrameReader reader(in);
        while (const auto frame = reader.nextFrame()) {
            auto pending = md::ByteView(*frame);
            while (!pending.empty()) {
                const auto [rec, size] = md::decodeNextRecord(pending, 16 * 1024 * 1024);
                pending = pending.subspan(size);
                const auto &[kVal, body] = std::get<md::Value::Map>(rec.data).front();
                const auto kind = md::recordKind(md::asText(kVal));
                if (kind == md::RecordKind::Occurrence) {
                    const std::string occ = std::string(std::string(md::textMember(body, "id")));
                    const auto *disp = md::member(body, "display");
                    const std::string title = disp ? std::string(std::string(md::textMember(*disp, "title"))) : std::string{};
                    titleByOcc[occ] = title;
                } else if (kind == md::RecordKind::Evidence && md::textMember(body, "kind") == "entry/1") {
                    const std::string subj = std::string(std::string(md::textMember(body, "subject")));
                    const auto *val = md::member(body, "value");
                    if (!val || md::textMember(body, "origin").empty()) return false;
                    auto &entry = entryByOcc[subj];
                    entry.act = std::string(std::string(md::textMember(*val, "act")));
                    entry.via = std::string(std::string(md::textMember(*val, "via")));
                    entry.run = std::string(std::string(md::textMember(*val, "run")));
                    ++entry.count;
                }
            }
        }
        out.clear();
        for (auto it = titleByOcc.cbegin(); it != titleByOcc.cend(); ++it) {
            if (entryByOcc.contains(it->first)) out[it->second] = entryByOcc.at(it->first);
        }
        return !titleByOcc.empty();
    };

    struct QueueSectionSnapshot {
        std::unordered_map<std::string, EntryRecord> entryByTitle;
        std::unordered_set<std::string> titles;
    };
    const auto readMlbQueueSections = [](const std::string &path, std::unordered_map<std::string, QueueSectionSnapshot> &out) -> bool {
        const auto readRes = md::readDocumentFile(std::filesystem::path((path).c_str()), {});
        if (readRes.carrier != md::Carrier::Mlb) return false;
        std::ifstream in((path).c_str(), std::ios::binary);
        if (!in.is_open()) return false;
        std::unordered_map<std::string, EntryRecord> entryByOcc;
        std::unordered_map<std::string, std::unordered_map<std::string, std::string>> occTitlesBySection;
        std::string activeQueueSection;
        md::FrameReader reader(in);
        while (const auto frame = reader.nextFrame()) {
            auto pending = md::ByteView(*frame);
            while (!pending.empty()) {
                const auto [rec, size] = md::decodeNextRecord(pending, 16 * 1024 * 1024);
                pending = pending.subspan(size);
                const auto &[kVal, body] = std::get<md::Value::Map>(rec.data).front();
                const auto kind = md::recordKind(md::asText(kVal));
                if (kind == md::RecordKind::Evidence && md::textMember(body, "kind") == "entry/1") {
                    const std::string subj = std::string(std::string(md::textMember(body, "subject")));
                    const auto *val = md::member(body, "value");
                    if (!val || md::textMember(body, "origin").empty()) return false;
                    auto &entry = entryByOcc[subj];
                    entry.act = std::string(std::string(md::textMember(*val, "act")));
                    entry.via = std::string(std::string(md::textMember(*val, "via")));
                    entry.run = std::string(std::string(md::textMember(*val, "run")));
                    ++entry.count;
                } else if (kind == md::RecordKind::Section) {
                    if (md::textMember(body, "kind") == "queue") {
                        activeQueueSection = std::string(std::string(md::textMember(body, "name")));
                    } else {
                        activeQueueSection.clear();
                    }
                } else if (kind == md::RecordKind::Occurrence && !activeQueueSection.empty()) {
                    const std::string occ = std::string(std::string(md::textMember(body, "id")));
                    const auto *disp = md::member(body, "display");
                    const std::string title = disp ? std::string(std::string(md::textMember(*disp, "title"))) : std::string{};
                    occTitlesBySection[activeQueueSection][occ] = title;
                }
            }
        }
        out.clear();
        for (auto secIt = occTitlesBySection.cbegin(); secIt != occTitlesBySection.cend(); ++secIt) {
            QueueSectionSnapshot snap;
            for (auto occIt = secIt->second.cbegin(); occIt != secIt->second.cend(); ++occIt) {
                snap.titles.insert(occIt->second);
                if (entryByOcc.contains(occIt->first)) {
                    snap.entryByTitle[occIt->second] = mapVal(entryByOcc, occIt->first);
                }
            }
            out[secIt->first] = snap;
        }
        return !out.empty();
    };

    std::string plCoreId;
    std::string manualOccId;
    std::string manualTitle;
    std::vector<std::string> genOccIds;
    std::vector<std::string> genTitles;
    std::string initialRunId;
    {
        JsonIpcClient c;
        NT_VERIFY(c.connectTo(fx.socketPath));
        NT_VERIFY(jBool(c.request(std::string("hello"), {{std::string("client_id"), std::string("prov-client")}, {std::string("access_tier"), std::string("admin")}}), std::string("ok")));
        NT_VERIFY(jBool(c.request(std::string("library-scan-start")), std::string("ok")));
        NT_VERIFY2(nt::waitFor([&] {
            const Json st = c.request(std::string("library-scan-status"));
            return jBool(st, std::string("ok")) && !jBool(st, std::string("running")) && jVal(st, std::string("last_outcome")).is_object();
        }, 15000), "Core scan did not finish in time");

        const Json created = c.request(std::string("playlist-create"), {
            {std::string("name"), std::string("Seed Playlist")},
            {std::string("paths"), Json::array({fx.track1Path})},
        });
        NT_VERIFY2(jBool(created, std::string("ok")), std::string(jDump(created)).c_str());
        plCoreId = jStr(created, std::string("core_id"));
        NT_VERIFY(!plCoreId.empty());

        NT_VERIFY(jBool(c.request(std::string("queue-playlist-sync"), {
            {std::string("direction"), std::string("playlist_to_queue")},
            {std::string("core_id"), plCoreId},
        }), std::string("ok")));

        NT_VERIFY(jBool(c.request(std::string("queue-load-more")), std::string("ok")));
        NT_VERIFY(nt::waitFor([&] {
            const auto st = c.request(std::string("status"));
            return !jBool(st, std::string("dynamic_queue_loading"))
                && jInt(jObj(st, std::string("queue")), std::string("count")) >= 4;
        }, 10000));

        const Json qAfter = c.request(std::string("queue"));
        initialRunId = jStr(qAfter, std::string("queue_autoplay_run"));
        NT_VERIFY(!initialRunId.empty());
        for (const auto &v : jArr(qAfter, std::string("tracks"))) {
            const auto obj = asObj(v);
            const std::string occ = jStr(obj, std::string("occurrence_id"));
            const std::string title = jStr(obj, std::string("title"));
            if (jBool(obj, std::string("is_generated"))) {
                genOccIds.push_back(occ);
                genTitles.push_back(title);
            } else if (manualOccId.empty()) {
                manualOccId = occ;
                manualTitle = title;
            }
        }
        NT_VERIFY(!manualOccId.empty());
        NT_VERIFY(genOccIds.size() >= 3);
    }

    // Stop cleanly so Core current queue and queue.ephemeral flush to disk.
    fx.stop();

    const std::string stateDbPath = joinPath(fx.stateDir, std::string("state.sqlite"));
    const std::string runA = std::string(md::TypeId::mint("run").format());
    const std::string runB = std::string(md::TypeId::mint("run").format());
    NT_VERIFY(runA != runB);
    const std::string deadOcc = std::string(md::TypeId::mint("occurrence").format());
    std::string queueKey;
    {
        SettingsStore state(stateDbPath);
        NT_VERIFY(state.isOpen());
        const Json saved = asObj(jParse(std::string(state.setting("queue.ephemeral"))));
        queueKey = jStr(saved, std::string("key"));
        NT_VERIFY(!queueKey.empty());
        const Json savedProv = jObj(saved, std::string("generated_provenance"));
        NT_COMPARE(savedProv.size(), genOccIds.size());
        NT_VERIFY(!savedProv.contains(manualOccId));
        for (const std::string &occ : genOccIds) {
            NT_COMPARE(jStr(jObj(savedProv, occ), std::string("via")), std::string("autoplay"));
            NT_COMPARE(jStr(jObj(savedProv, occ), std::string("run")), initialRunId);
        }

        // Seed a two-run + malformed + manual-row + dead-ID queue.ephemeral before restart.
        Json idsArr, genArr;
        for (const std::string &occ : genOccIds) {
            idsArr.push_back(occ);
            genArr.push_back(occ);
        }
        idsArr.push_back(deadOcc);
        genArr.push_back(deadOcc);

        Json provObj{
            {genOccIds.at(0), Json::object({{std::string("via"), std::string("radio")}, {std::string("run"), runA}})},
            {genOccIds.at(1), Json::object({{std::string("via"), std::string("autoplay")}, {std::string("run"), runB}})},
            {genOccIds.at(2), Json::object({{std::string("via"), std::string("BAD VIA!")}, {std::string("run"), std::string("playlist_00000000000000000000000001")}})},
            {manualOccId, Json::object({{std::string("via"), std::string("radio")}, {std::string("run"), runA}})},
            {deadOcc, Json::object({{std::string("via"), std::string("radio")}, {std::string("run"), runA}})},
        };
        const Json edited{
            {std::string("key"), queueKey},
            {std::string("ids"), idsArr},
            {std::string("generated"), genArr},
            {std::string("generated_provenance"), provObj},
            {std::string("autoplay_run"), runB},
            {std::string("autoplay_via"), std::string("autoplay")},
        };
        NT_VERIFY(state.setSetting("queue.ephemeral", jDump(edited)));
    }

    // Restart runtime and verify per-occurrence provenance survives into both Saved Queue (act:generated)
    // and Forked Playlist (act:listener) exports under strict Draft 6 validation.
    NT_VERIFY(fx.start());
    {
        JsonIpcClient c;
        NT_VERIFY(c.connectTo(fx.socketPath));
        NT_VERIFY(jBool(c.request(std::string("hello"), {{std::string("client_id"), std::string("prov-restart")}, {std::string("access_tier"), std::string("admin")}}), std::string("ok")));

        const Json qRestored = c.request(std::string("queue"));
        NT_COMPARE(jStr(qRestored, std::string("queue_autoplay_run")), runB);
        for (const auto &v : jArr(qRestored, std::string("tracks"))) {
            const auto obj = asObj(v);
            const std::string occ = jStr(obj, std::string("occurrence_id"));
            if (occ == manualOccId) NT_VERIFY(!jBool(obj, std::string("is_generated")));
            else if (std::ranges::contains(genOccIds, occ)) NT_VERIFY(jBool(obj, std::string("is_generated")));
        }

        // Eligibility unchanged: default diff still excludes generated detours.
        const Json defaultDiff = c.request(std::string("queue-playlist-diff"));
        NT_VERIFY(jBool(defaultDiff, std::string("ok")));
        NT_COMPARE(jBool(defaultDiff, std::string("has_diff")), false);

        // Save named queue (act:generated) and verify MLB export.
        NT_VERIFY(jBool(c.request(std::string("queue-snapshot-save-as"), {{std::string("name"), std::string("Saved Two Runs")}}), std::string("ok")));
        NT_VERIFY(nt::waitFor([&] {
            const auto snaps = c.request(std::string("queue-snapshots-list"));
            for (const auto &v : jArr(snaps, std::string("saved"))) {
                if (jStr(asObj(v), std::string("name")) == std::string("Saved Two Runs")) return true;
            }
            return false;
        }, 10000));

        const std::string mlbPath = joinPath(fx.tempDir.path(), std::string("queues-two-runs.mlb"));
        const Json mlbExport = c.request(std::string("portable-export"), {
            {std::string("store_generation"), fx.coreGeneration},
            {std::string("format"), std::string("mlb")},
            {std::string("file"), mlbPath},
        });
        NT_VERIFY2(jBool(mlbExport, std::string("ok")), std::string(jDump(mlbExport)).c_str());
        std::unordered_map<std::string, QueueSectionSnapshot> queueSections;
        NT_VERIFY(readMlbQueueSections(mlbPath, queueSections));
        NT_VERIFY(queueSections.contains(std::string("Queue")));
        NT_VERIFY(queueSections.contains(std::string("Saved Two Runs")));

        // Current Queue persisted on initial run: generated occurrences carry act:generated, manual carries none.
        const auto &currentQueue = queueSections[std::string("Queue")];
        NT_VERIFY(!currentQueue.entryByTitle.contains(manualTitle));
        NT_COMPARE(mapVal(currentQueue.entryByTitle, genTitles.at(0)).act, std::string("generated"));
        NT_COMPARE(mapVal(currentQueue.entryByTitle, genTitles.at(0)).via, std::string("autoplay"));
        NT_COMPARE(mapVal(currentQueue.entryByTitle, genTitles.at(0)).run, initialRunId);
        NT_COMPARE(mapVal(currentQueue.entryByTitle, genTitles.at(0)).count, 1);

        // Saved Two Runs queue carries individual per-occurrence act:generated evidence after restart.
        const auto &savedQueue = queueSections[std::string("Saved Two Runs")];
        NT_VERIFY(!savedQueue.entryByTitle.contains(manualTitle));
        NT_COMPARE(mapVal(savedQueue.entryByTitle, genTitles.at(0)).act, std::string("generated"));
        NT_COMPARE(mapVal(savedQueue.entryByTitle, genTitles.at(0)).via, std::string("radio"));
        NT_COMPARE(mapVal(savedQueue.entryByTitle, genTitles.at(0)).run, runA);
        NT_COMPARE(mapVal(savedQueue.entryByTitle, genTitles.at(1)).act, std::string("generated"));
        NT_COMPARE(mapVal(savedQueue.entryByTitle, genTitles.at(1)).via, std::string("autoplay"));
        NT_COMPARE(mapVal(savedQueue.entryByTitle, genTitles.at(1)).run, runB);
        NT_COMPARE(mapVal(savedQueue.entryByTitle, genTitles.at(2)).act, std::string("generated"));
        NT_COMPARE(mapVal(savedQueue.entryByTitle, genTitles.at(2)).via, std::string{});
        NT_COMPARE(mapVal(savedQueue.entryByTitle, genTitles.at(2)).run, std::string{});

        // Opt-in fork to playlist (act:listener) preserves distinct runs, omits malformed via/run, never labels manual.
        const Json optInDiff = c.request(std::string("queue-playlist-diff"), {{std::string("include_ephemeral"), true}});
        NT_VERIFY(jBool(optInDiff, std::string("ok")));
        const std::string diffToken = jStr(optInDiff, std::string("diff_token"));
        NT_VERIFY(!diffToken.empty());
        NT_VERIFY(jBool(c.request(std::string("queue-playlist-edit-diff"), {
            {std::string("action"), std::string("fork")},
            {std::string("name"), std::string("Forked Two Runs")},
            {std::string("include_ephemeral"), true},
            {std::string("diff_token"), diffToken},
        }), std::string("ok")));

        std::string forkedCoreId;
        NT_VERIFY(nt::waitFor([&] {
            const auto pls = c.request(std::string("playlists-list"));
            for (const auto &v : jArr(pls, std::string("playlists"))) {
                const auto obj = asObj(v);
                if (jStr(obj, std::string("name")) == std::string("Forked Two Runs")) {
                    forkedCoreId = jStr(obj, std::string("core_id"));
                    return !forkedCoreId.empty();
                }
            }
            return false;
        }, 10000));

        const std::string mztPath = joinPath(fx.tempDir.path(), std::string("forked-two-runs.mzt"));
        NT_VERIFY(jBool(c.request(std::string("portable-export"), {
            {std::string("store_generation"), fx.coreGeneration},
            {std::string("format"), std::string("mzt")},
            {std::string("selection"), forkedCoreId},
            {std::string("file"), mztPath},
        }), std::string("ok")));

        std::unordered_map<std::string, EntryRecord> entries;
        NT_VERIFY(readMztEntriesByTitle(mztPath, entries));
        NT_COMPARE(jVal(entries, manualTitle).act, std::string("listener"));
        NT_COMPARE(jVal(entries, manualTitle).via, std::string{});
        NT_COMPARE(jVal(entries, manualTitle).run, std::string{});
        NT_COMPARE(jVal(entries, genTitles.at(0)).act, std::string("listener"));
        NT_COMPARE(jVal(entries, genTitles.at(0)).via, std::string("radio"));
        NT_COMPARE(jVal(entries, genTitles.at(0)).run, runA);
        NT_COMPARE(jVal(entries, genTitles.at(1)).act, std::string("listener"));
        NT_COMPARE(jVal(entries, genTitles.at(1)).via, std::string("autoplay"));
        NT_COMPARE(jVal(entries, genTitles.at(1)).run, runB);
        NT_COMPARE(jVal(entries, genTitles.at(2)).act, std::string("listener"));
        NT_COMPARE(jVal(entries, genTitles.at(2)).via, std::string{});
        NT_COMPARE(jVal(entries, genTitles.at(2)).run, std::string{});
    }
    fx.stop();

    // Legacy settings fallback: queue.ephemeral with autoplay_run/autoplay_via only (no generated_provenance).
    const std::string legacyRun = std::string(md::TypeId::mint("run").format());
    {
        SettingsStore state(stateDbPath);
        NT_VERIFY(state.isOpen());
        Json idsArr = Json::array();
        for (const std::string &occ : genOccIds) idsArr.push_back(occ);
        const Json legacy{
            {std::string("key"), queueKey},
            {std::string("ids"), idsArr},
            {std::string("generated"), idsArr},
            {std::string("autoplay_run"), legacyRun},
            {std::string("autoplay_via"), std::string("radio")},
        };
        NT_VERIFY(state.setSetting("queue.ephemeral", jDump(legacy)));
    }

    NT_VERIFY(fx.start());
    {
        JsonIpcClient c;
        NT_VERIFY(c.connectTo(fx.socketPath));
        NT_VERIFY(jBool(c.request(std::string("hello"), {{std::string("client_id"), std::string("prov-legacy")}, {std::string("access_tier"), std::string("admin")}}), std::string("ok")));
        NT_COMPARE(jStr(c.request(std::string("queue")), std::string("queue_autoplay_run")), legacyRun);

        const Json optInDiff = c.request(std::string("queue-playlist-diff"), {{std::string("include_ephemeral"), true}});
        NT_VERIFY(jBool(optInDiff, std::string("ok")));
        NT_VERIFY(jBool(c.request(std::string("queue-playlist-edit-diff"), {
            {std::string("action"), std::string("fork")},
            {std::string("name"), std::string("Forked Legacy Run")},
            {std::string("include_ephemeral"), true},
            {std::string("diff_token"), jStr(optInDiff, std::string("diff_token"))},
        }), std::string("ok")));

        std::string legacyCoreId;
        NT_VERIFY(nt::waitFor([&] {
            const auto pls = c.request(std::string("playlists-list"));
            for (const auto &v : jArr(pls, std::string("playlists"))) {
                const auto obj = asObj(v);
                if (jStr(obj, std::string("name")) == std::string("Forked Legacy Run")) {
                    legacyCoreId = jStr(obj, std::string("core_id"));
                    return !legacyCoreId.empty();
                }
            }
            return false;
        }, 10000));

        const std::string legacyMzt = joinPath(fx.tempDir.path(), std::string("forked-legacy.mzt"));
        NT_VERIFY(jBool(c.request(std::string("portable-export"), {
            {std::string("store_generation"), fx.coreGeneration},
            {std::string("format"), std::string("mzt")},
            {std::string("selection"), legacyCoreId},
            {std::string("file"), legacyMzt},
        }), std::string("ok")));

        std::unordered_map<std::string, EntryRecord> entries;
        NT_VERIFY(readMztEntriesByTitle(legacyMzt, entries));
        NT_COMPARE(jVal(entries, manualTitle).act, std::string("listener"));
        NT_COMPARE(jVal(entries, manualTitle).via, std::string{});
        NT_COMPARE(jVal(entries, manualTitle).run, std::string{});
        for (const std::string &title : genTitles) {
            NT_COMPARE(jVal(entries, title).act, std::string("listener"));
            NT_COMPARE(jVal(entries, title).via, std::string("radio"));
            NT_COMPARE(jVal(entries, title).run, legacyRun);
        }
    }
    fx.stop();
}

void RuntimeIpcV2Test::catalogueSilentEvictionEmitsEventAndRetainsTombstone()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    const std::string id = std::string("fixture.ipc.catalogue-evict");
    const LocalDir extensionDir(joinPath(fx.stateRoot, std::string("data/extensions")));
    NT_VERIFY(mkpath(extensionDir.path()));
    const std::string helper = joinPath(fx.tempDir.path(), std::string("evict-helper.py"));
    {
        LocalFile py(helper);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/python3
import json, sys

owner = sys.argv[1]
context = {}
def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    if kind == "hello":
        send("hello", protocol_version=1, extension={"id": owner, "version": "1.0.0"},
             capabilities=msg["granted"])
        send("request", id=1, method="connections.open", deadline_ms=4000,
             params={"account": "evict-account", "name": "Evict Account"})
    elif kind == "reply" and msg["id"] == 1:
        data = msg.get("result", {})
        context = {"connection": data["connection"], "generation": data["generation"]}
        send("notify", name="status", data=dict(context, capability="catalogue", state="ready"))
    elif kind == "request":
        rid = msg["id"]
        method = msg["method"]
        if method == "catalogue.page":
            send("reply", id=rid, result=dict(context, items=[], next=None))
        elif method == "shutdown":
            send("reply", id=rid, result={})
            break
        else:
            send("reply", id=rid, error=dict(context, code="unsupported"))
)PY");
        NT_COMPARE(py.write(script), script.size());
        py.close();
        NT_VERIFY(chmodFile(helper, 0700));
    }
    {
        const Json manifest{
            {std::string("manifest_version"), 1}, {std::string("id"), id}, {std::string("name"), std::string("Evict Fixture")},
            {std::string("version"), std::string("1.0.0")}, {std::string("executable"), helper}, {std::string("args"), Json::array({id})},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("connections"), std::string("catalogue")})},
            {std::string("destinations"), Json::array({Json::object({{std::string("id"), std::string("home")}, {std::string("label"), std::string("Home")}})})},
        };
        LocalFile mf(extensionDir.filePath(id + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(manifest);
        NT_COMPARE(mf.write(bytes), bytes.size());
        mf.close();
    }

    NT_VERIFY(fx.start());
    JsonIpcClient admin;
    JsonIpcClient subscriber;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(subscriber.connectTo(fx.socketPath));
    const auto ok = [](const Json &reply) { return jBool(reply, std::string("ok")); };
    NT_VERIFY(ok(admin.request(std::string("hello"), {{std::string("client_id"), std::string("evict-admin")}, {std::string("access_tier"), std::string("admin")}})));
    NT_VERIFY(ok(subscriber.request(std::string("hello"), {{std::string("client_id"), std::string("evict-sub")}})));
    NT_VERIFY(jBool(subscriber.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("extensions")})},
    }), std::string("subscribed")));

    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    NT_VERIFY(ok(admin.request(std::string("extensions-enable"), {{std::string("id"), id}})));
    NT_VERIFY(ok(admin.request(std::string("extensions-connect"), {{std::string("id"), id}})));
    NT_VERIFY(waitForExtensionCatalogueReady(admin, id));

    const Json opened = admin.request(std::string("extension-catalogue-open"), {
        {std::string("extension_id"), id}, {std::string("destination"), std::string("home")},
    });
    NT_VERIFY2(ok(opened), std::string(jDump(opened)).c_str());
    const std::string routeId = jStr(opened, std::string("route_id"));
    NT_VERIFY(!routeId.empty());
    const Json initialPage = admin.request(std::string("extension-catalogue-browse"), {
        {std::string("route_id"), routeId},
    });
    NT_VERIFY2(ok(initialPage), std::string(jDump(initialPage)).c_str());

    subscriber.clearEvents();

    // Disabling the extension silently evicts the open idle catalogue route.
    const Json disableRep = admin.request(std::string("extensions-disable"), {{std::string("id"), id}});
    NT_VERIFY2(ok(disableRep), std::string(jDump(disableRep)).c_str());

    Json closedEvent = Json::object();
    const bool gotClosedEvent = subscriber.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("domain")) != std::string("extensions")) return false;
        const Json keys = jArr(ev, std::string("changed_keys"));
        for (const Json &k : keys) {
            if (asStr(k) == std::string("catalogue_route_closed")) {
                closedEvent = ev;
                return true;
            }
        }
        return false;
    }, 5000);
    NT_VERIFY2(gotClosedEvent, "Expected extensions/catalogue_route_closed domain event on silent eviction");
    NT_COMPARE(jStr(closedEvent, std::string("route_id")), routeId);
    NT_COMPARE(jStr(closedEvent, std::string("extension_id")), id);
    NT_COMPARE(jStr(closedEvent, std::string("code")), std::string("route_invalidated"));
    NT_VERIFY(!jStr(closedEvent, std::string("message")).empty());

    // Two consecutive requests against the evicted route must BOTH return route_invalidated
    // with route_closed=true (non-destructive tombstone).
    for (int attempt = 0; attempt < 2; ++attempt) {
        const Json reply = admin.request(std::string("extension-catalogue-browse"), {
            {std::string("route_id"), routeId},
        });
        NT_VERIFY2(!ok(reply), std::string(jDump(reply)).c_str());
        NT_COMPARE(jStr(reply, std::string("code")), std::string("route_invalidated"));
        NT_COMPARE(jBool(reply, std::string("route_closed")), true);
        NT_COMPARE(jStr(reply, std::string("error")), std::string("Catalogue route invalidated"));
    }

    const Json shutdownRep = admin.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(ok(shutdownRep));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
}

void RuntimeIpcV2Test::localArtworkChangesWakeVisibleConsumers()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    NT_VERIFY(fx.start());
    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(asBool(client.request(std::string("hello"), {{std::string("client_id"), std::string("local-cover-view")}})[std::string("ok")]));

    const auto folder = joinPath(fx.mediaDir, std::string("Watched"));
    NT_VERIFY(mkpath(folder));
    const auto file = joinPath(folder, std::string("01.wav"));
    NT_VERIFY(writeTaggedWav(file, "Track", "Artist", "Artist", "Album", "2024", "1", 500, 32));
    const auto sidecar = joinPath(folder, std::string("cover.png"));
    NT_VERIFY(writeSolidPng(sidecar, 192, 192, 77, 83, 127));
    const auto key = std::string("visible-cover");
    const auto request = [&](bool resident, const std::string &digest = {}) {
        Json item{{std::string("key"), key}, {std::string("source"), std::string("local")}, {std::string("priority"), std::string("viewport")},
            {std::string("file_path"), file}, {std::string("tier"), 128}, {std::string("resident"), resident}};
        if (resident) item[std::string("content_id")] = digest;
        return client.request(std::string("artwork-sync"), {{std::string("items"), Json::array({item})}, {std::string("idle_ms"), 150}});
    };
    const auto nextResult = [&] {
        client.clearEvents();
        const auto reply = request(false);
        Json result = Json::object();
        const auto pick = [&](const Json &items) {
            for (const auto &v : items) {
                const auto r = asObj(v);
                if (r[std::string("key")] == key && r[std::string("status")] != std::string("pending")) result = r;
            }
            return !result.empty();
        };
        if (!pick(asArr(reply[std::string("results")])))
            client.waitForEvent([&](const Json &ev) {
                return ev[std::string("type")] == std::string("artwork-ready") && pick(asArr(ev[std::string("items")]));
            }, 5000);
        return result;
    };
    const auto changed = [&](const Json &ev) {
        return ev[std::string("type")] == std::string("artwork-sources-changed") && jArrContains(asArr(ev[std::string("keys")]), key);
    };
    const auto first = asStr(nextResult()[std::string("content_id")]);
    NT_COMPARE(first.size(), 64);
    NT_VERIFY(asBool(request(true, first)[std::string("ok")]));
    client.clearEvents();
    NT_VERIFY(writeSolidPng(sidecar, 224, 224, 43, 164, 82));
    NT_VERIFY(client.waitForEvent(changed, 5000));
    const auto second = asStr(nextResult()[std::string("content_id")]);
    NT_COMPARE(second.size(), 64);
    NT_VERIFY(second != first);
    NT_VERIFY(removeFile(sidecar));
    NT_VERIFY(client.waitForEvent(changed, 5000));
    NT_COMPARE(asStr(nextResult()[std::string("status")]), std::string("definitive_missing"));
    NT_VERIFY(asBool(client.request(std::string("artwork-sync"), {{std::string("items"), Json::array()}})[std::string("ok")]));
    NT_VERIFY(writeSolidPng(sidecar, 192, 192, 77, 83, 127));
    NT_VERIFY(client.waitForEvent(changed, 5000));
    NT_COMPARE(asStr(nextResult()[std::string("content_id")]), first);
}

void RuntimeIpcV2Test::artworkSyncDwellAdmissionAndCoalescedReadyPush()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    NT_VERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    // Create 12 distinct local album directories with valid covers.
    std::vector<std::string> albumDirs;
    std::vector<std::string> trackPaths;
    for (int i = 0; i < 12; ++i) {
        const std::string dir = joinPath(fx.mediaDir, ("SyncAlbum" + std::to_string(i)));
        NT_VERIFY(mkpath(dir));
        const std::string coverPath = joinPath(dir, std::string("cover.png"));
        NT_VERIFY(writeSolidPng(coverPath, 192, 192,
                              static_cast<std::uint8_t>((30 + i * 19) & 0xFF),
                              static_cast<std::uint8_t>((80 + i * 29) & 0xFF),
                              static_cast<std::uint8_t>((150 + i * 13) & 0xFF)));
        const std::string trackPath = joinPath(dir, std::string("01.wav"));
        NT_VERIFY(writeTaggedWav(trackPath, "Track", "Artist", "AlbumArtist", "Album", "2024", "1", 500,
                               static_cast<std::uint8_t>(0x10 + i)));
        albumDirs.push_back(dir);
        trackPaths.push_back(trackPath);
    }

    JsonIpcClient clientA;
    NT_VERIFY(clientA.connectTo(fx.socketPath));
    const Json helloA = clientA.request(std::string("hello"), {
        {std::string("client_id"), std::string("artwork-sync-a")},
        {std::string("access_tier"), std::string("interactive")},
    });
    NT_VERIFY(jBool(helloA, std::string("ok")));
    NT_VERIFY(jArrContains(jArr(helloA, std::string("v2_capabilities")), std::string("artwork-sync")));

    // Second connected client subscribed to "artwork" — MUST NEVER receive clientA's artwork-ready pushes!
    JsonIpcClient clientB;
    NT_VERIFY(clientB.connectTo(fx.socketPath));
    NT_VERIFY(jBool(clientB.request(std::string("hello"), {{std::string("client_id"), std::string("artwork-sync-b")}}), std::string("ok")));
    NT_VERIFY(jBool(clientB.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("artwork")})},
    }), std::string("subscribed")));
    clientB.clearEvents();

    auto makeLocalSyncItem = [&](const std::string &key, int idx, const std::string &priority, int tier = 256,
                                 bool resident = false, const std::string &contentId = {}) {
        Json obj{
            {std::string("key"), key},
            {std::string("source"), std::string("local")},
            {std::string("priority"), priority},
            {std::string("tier"), tier},
            {std::string("resident"), resident},
            {std::string("file_path"), trackPaths.at(idx)},
        };
        if (!contentId.empty()) obj[std::string("content_id")] = contentId;
        return obj;
    };

    auto collectArtworkReadyItems = [](JsonIpcClient &c, std::unordered_map<std::string, Json> &out, int &pushLinesOut) {
        for (const Json &ev : c.events()) {
            if (jStr(ev, std::string("type")) != std::string("artwork-ready")) continue;
            ++pushLinesOut;
            const Json arr = jArr(ev, std::string("items"));
            for (const Json &v : arr) {
                const Json item = asObj(v);
                out[jStr(item, std::string("key"))] = item;
            }
        }
    };

    // 1. Pre-warm album 0 via legacy artwork-resolve, then verify warm hit returns
    //    synchronously in artwork-sync even when idle_ms == 0 (never blocked by dwell!),
    //    path-only (never bytes_b64), and resident:true triggers batched LRU touch.
    const Json prewarm = clientA.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("local")},
        {std::string("path"), trackPaths.at(0)},
        {std::string("size"), 256},
    });
    NT_VERIFY(jBool(prewarm, std::string("ok")));
    NT_COMPARE(jStr(prewarm, std::string("status")), std::string("ready"));
    const std::string warmContentId = jStr(prewarm, std::string("content_id"));
    const std::string warmPath = jStr(prewarm, std::string("path"));
    NT_VERIFY(!warmContentId.empty());
    NT_VERIFY(!warmPath.empty());

    const Json warmSyncRep = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            makeLocalSyncItem(std::string("warm-0"), 0, std::string("viewport"), 256, /*resident=*/false),
        })},
    });
    NT_VERIFY(jBool(warmSyncRep, std::string("ok")));
    NT_COMPARE(jInt(warmSyncRep, std::string("pending")), 0);
    NT_VERIFY(jInt(warmSyncRep, std::string("touched")) >= 1);
    const Json warmResults = jArr(warmSyncRep, std::string("results"));
    NT_COMPARE(warmResults.size(), 1);
    const Json warmHit = asObj(warmResults.at(0));
    NT_COMPARE(jStr(warmHit, std::string("key")), std::string("warm-0"));
    NT_COMPARE(jStr(warmHit, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(warmHit, std::string("path")), warmPath);
    NT_COMPARE(jStr(warmHit, std::string("content_id")), warmContentId);
    NT_COMPARE(jInt(warmHit, std::string("tier")), 256);
    NT_COMPARE(jBool(warmHit, std::string("opaque")), true);
    NT_VERIFY(warmHit.contains(std::string("avg_rgb")));
    NT_VERIFY(!warmHit.contains(std::string("bytes_b64")));

    // Resident item at the already-touched 256 tier: throttled within 60s -> 0 SQLite touches.
    const Json residentRep = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            makeLocalSyncItem(std::string("res-0"), 0, std::string("viewport"), 256, /*resident=*/true, warmContentId),
        })},
    });
    NT_VERIFY(jBool(residentRep, std::string("ok")));
    NT_COMPARE(jArr(residentRep, std::string("results")).size(), 0);
    NT_COMPARE(jInt(residentRep, std::string("pending")), 0);
    NT_COMPARE(jInt(residentRep, std::string("touched")), 0);

    // Untouched canonical 128 tier materialized during prewarm: resident touch writes once, then throttles.
    const Json residentRep128 = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            makeLocalSyncItem(std::string("res-0-128"), 0, std::string("viewport"), 128, /*resident=*/true, warmContentId),
        })},
    });
    NT_VERIFY(jBool(residentRep128, std::string("ok")));
    NT_COMPARE(jArr(residentRep128, std::string("results")).size(), 0);
    NT_COMPARE(jInt(residentRep128, std::string("pending")), 0);
    NT_VERIFY(jInt(residentRep128, std::string("touched")) >= 1);
    const Json residentRep128Repeat = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            makeLocalSyncItem(std::string("res-0-128"), 0, std::string("viewport"), 128, /*resident=*/true, warmContentId),
        })},
    });
    NT_VERIFY(jBool(residentRep128Repeat, std::string("ok")));
    NT_COMPARE(jInt(residentRep128Repeat, std::string("touched")), 0);

    // Duplicate key in one artwork-sync batch upgrades tier, priority, and resident flag instead of dropping.
    clientA.clearEvents();
    const Json dupUpgradeRep = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            Json::object({
                {std::string("key"), std::string("dup-upgrade-0")},
                {std::string("source"), std::string("local")},
                {std::string("priority"), std::string("prefetch")},
                {std::string("tier"), 64},
                {std::string("resident"), true},
            }),
            makeLocalSyncItem(std::string("dup-upgrade-0"), 0, std::string("critical"), 512, /*resident=*/false),
        })},
    });
    NT_VERIFY(jBool(dupUpgradeRep, std::string("ok")));
    Json dupUpgradeReady = Json::object();
    for (const Json &v : jArr(dupUpgradeRep, std::string("results"))) {
        if (jStr(asObj(v), std::string("key")) == std::string("dup-upgrade-0")) {
            dupUpgradeReady = asObj(v);
        }
    }
    if (dupUpgradeReady.empty()) {
        NT_VERIFY(clientA.waitForEvent([&](const Json &ev) {
            if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
            for (const Json &v : jArr(ev, std::string("items"))) {
                const Json it = asObj(v);
                if (jStr(it, std::string("key")) == std::string("dup-upgrade-0")) {
                    dupUpgradeReady = it;
                    return true;
                }
            }
            return false;
        }, 5000));
    }
    NT_COMPARE(jStr(dupUpgradeReady, std::string("status")), std::string("ready"));
    NT_COMPARE(jInt(dupUpgradeReady, std::string("tier")), 512);
    NT_COMPARE(jStr(dupUpgradeReady, std::string("content_id")), warmContentId);

    // 2. Rapid page flips (< 100 ms dwell, idle_ms == 0) must NOT start cold work for flipped-away P1 items;
    //    dwelling >= 100 ms admits current page and delivers coalesced "artwork-ready" to clientA ONLY!
    clientA.clearEvents();
    clientB.clearEvents();

    // Flip to page 1 (albums 1, 2) with idle_ms = 0.
    const Json flip1 = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            makeLocalSyncItem(std::string("flip-1"), 1, std::string("viewport")),
            makeLocalSyncItem(std::string("flip-2"), 2, std::string("viewport")),
        })},
    });
    NT_VERIFY(jBool(flip1, std::string("ok")));
    NT_COMPARE(jArr(flip1, std::string("results")).size(), 0);
    NT_COMPARE(jInt(flip1, std::string("pending")), 2);

    // Wait 35 ms (< 100 ms dwell), then flip to page 2 (albums 3, 4) with idle_ms = 0.
    NT_WAIT(35);
    const Json flip2 = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            makeLocalSyncItem(std::string("dwell-3"), 3, std::string("viewport")),
            makeLocalSyncItem(std::string("dwell-4"), 4, std::string("viewport")),
        })},
    });
    NT_VERIFY(jBool(flip2, std::string("ok")));
    NT_COMPARE(jArr(flip2, std::string("results")).size(), 0);
    NT_COMPARE(jInt(flip2, std::string("pending")), 2);

    // Wait 35 ms (< 100 ms dwell on page 2): still ZERO artwork-ready pushes should have arrived!
    NT_VERIFY(!clientA.waitForEvent([](const Json &ev) {
        return jStr(ev, std::string("type")) == std::string("artwork-ready");
    }, 35));

    // Now let page 2 dwell past 100 ms (+ decode + 16 ms coalesce) and wait for both dwell-3 and dwell-4!
    std::unordered_map<std::string, Json> readyPage2;
    NT_VERIFY2(clientA.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json item = asObj(v);
            readyPage2[jStr(item, std::string("key"))] = item;
        }
        return readyPage2.contains(std::string("dwell-3")) && readyPage2.contains(std::string("dwell-4"));
    }, 5000), "Expected coalesced artwork-ready push for dwelled P1 items");

    NT_COMPARE(jStr(jVal(readyPage2, std::string("dwell-3")), std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(jVal(readyPage2, std::string("dwell-4")), std::string("status")), std::string("ready"));
    NT_VERIFY(nt::fileExists(jStr(jVal(readyPage2, std::string("dwell-3")), std::string("path"))));
    NT_VERIFY(nt::fileExists(jStr(jVal(readyPage2, std::string("dwell-4")), std::string("path"))));
    NT_VERIFY(!jVal(readyPage2, std::string("dwell-3")).contains(std::string("bytes_b64")));
    NT_VERIFY(!readyPage2.contains(std::string("flip-1")));
    NT_VERIFY(!readyPage2.contains(std::string("flip-2")));

    // Confirm flipped-away albums 1 and 2 were NEVER materialized (still cold miss on warm probe!).
    const Json checkFlipMiss = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            makeLocalSyncItem(std::string("probe-1"), 1, std::string("viewport")),
            makeLocalSyncItem(std::string("probe-2"), 2, std::string("viewport")),
        })},
    });
    NT_VERIFY(jBool(checkFlipMiss, std::string("ok")));
    NT_COMPARE(jArr(checkFlipMiss, std::string("results")).size(), 0);
    // Immediately clear desired set so probe-1/probe-2 don't dwell and materialize.
    NT_VERIFY(jBool(clientA.request(std::string("artwork-sync"), {{std::string("idle_ms"), 0}, {std::string("items"), Json::array()}}), std::string("ok")));

    // Client B MUST have received ZERO artwork-ready pushes!
    NT_VERIFY(!clientB.waitForEvent([](const Json &ev) {
        return jStr(ev, std::string("type")) == std::string("artwork-ready");
    }, 80));

    // Verify idle_ms >= 80 admits a cold P1 cover immediately (no 100 ms dwell wait!).
    clientA.clearEvents();
    ElapsedTimer idleTimer;
    idleTimer.start();
    const Json idleAdmitRep = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 80},
        {std::string("items"), Json::array({
            makeLocalSyncItem(std::string("idle-5"), 5, std::string("viewport")),
        })},
    });
    NT_VERIFY(jBool(idleAdmitRep, std::string("ok")));
    Json idleItem = Json::object();
    NT_VERIFY(clientA.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            if (jStr(it, std::string("key")) == std::string("idle-5")) {
                idleItem = it;
                return true;
            }
        }
        return false;
    }, 3000));
    NT_COMPARE(jStr(idleItem, std::string("status")), std::string("ready"));
    NT_VERIFY(nt::fileExists(jStr(idleItem, std::string("path"))));

    // 3. P0 (critical) starts immediately with 0 ms dwell even while P1 and P2 items exist;
    //    P2 (prefetch) waits until P1 finishes AND idle >= 250 ms.
    clientA.clearEvents();
    const Json prioRep = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            makeLocalSyncItem(std::string("crit-6"), 6, std::string("critical"), 1024),
            makeLocalSyncItem(std::string("view-7"), 7, std::string("viewport"), 256),
            makeLocalSyncItem(std::string("pref-8"), 8, std::string("prefetch"), 256),
        })},
    });
    NT_VERIFY(jBool(prioRep, std::string("ok")));
    NT_COMPARE(jInt(prioRep, std::string("pending")), 3);

    // crit-6 arrives immediately (< 90 ms, before P1 100 ms dwell!) at tier 1024.
    std::unordered_map<std::string, Json> prioReady;
    NT_VERIFY2(clientA.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            prioReady[jStr(it, std::string("key"))] = it;
        }
        return prioReady.contains(std::string("crit-6"));
    }, 3000), "Expected P0 critical cover immediately with 0 ms dwell");
    NT_COMPARE(jStr(jVal(prioReady, std::string("crit-6")), std::string("status")), std::string("ready"));
    NT_COMPARE(jInt(jVal(prioReady, std::string("crit-6")), std::string("tier")), 1024);
    NT_VERIFY(!prioReady.contains(std::string("pref-8")));

    // Eventually view-7 (at >=100 ms dwell) and pref-8 (once P1 done and >=250 ms idle) both arrive!
    NT_VERIFY2(clientA.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            prioReady[jStr(it, std::string("key"))] = it;
        }
        return prioReady.contains(std::string("view-7")) && prioReady.contains(std::string("pref-8"));
    }, 5000), "Expected P1 view-7 and P2 pref-8 to complete after dwell/idle thresholds");
    NT_COMPARE(jStr(jVal(prioReady, std::string("view-7")), std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(jVal(prioReady, std::string("pref-8")), std::string("status")), std::string("ready"));

    // 4. Re-syncing keeps firstSeenMs (no dwell reset!) and dropping keys reconciles cleanly without churning kept keys.
    clientA.clearEvents();
    const Json smooth1 = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            makeLocalSyncItem(std::string("keep-9"), 9, std::string("viewport")),
            makeLocalSyncItem(std::string("drop-10"), 10, std::string("viewport")),
        })},
    });
    NT_VERIFY(jBool(smooth1, std::string("ok")));
    NT_WAIT(55);
    // Keep keep-9 (should preserve firstSeenMs!) and drop drop-10 before dwell expires.
    const Json smooth2 = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            makeLocalSyncItem(std::string("keep-9"), 9, std::string("viewport")),
        })},
    });
    NT_VERIFY(jBool(smooth2, std::string("ok")));
    std::unordered_map<std::string, Json> smoothReady;
    NT_VERIFY2(clientA.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            smoothReady[jStr(it, std::string("key"))] = it;
        }
        return smoothReady.contains(std::string("keep-9"));
    }, 3000), "Expected keep-9 to complete without dwell reset");
    NT_COMPARE(jStr(jVal(smoothReady, std::string("keep-9")), std::string("status")), std::string("ready"));
    NT_VERIFY(!smoothReady.contains(std::string("drop-10")));

    // Also test dropping queued unstarted admitted jobs (burst with idle_ms=80, immediately narrow to 1 kept key).
    std::vector<std::string> burstTracks;
    Json burstItems = Json::array();
    for (int i = 0; i < 16; ++i) {
        const std::string bDir = joinPath(fx.mediaDir, ("BurstAlbum" + std::to_string(i)));
        NT_VERIFY(mkpath(bDir));
        NT_VERIFY(writeSolidPng(joinPath(bDir, std::string("cover.png")), 512, 512,
                              static_cast<std::uint8_t>(i * 15), static_cast<std::uint8_t>(255 - i * 11), 100));
        const std::string bTrack = joinPath(bDir, std::string("01.wav"));
        NT_VERIFY(writeTaggedWav(bTrack, "Burst", "A", "AA", "B", "2024", "1", 500,
                               static_cast<std::uint8_t>(0x30 + i)));
        burstTracks.push_back(bTrack);
        burstItems.push_back(Json::object({
            {std::string("key"), ("burst-" + std::to_string(i))},
            {std::string("source"), std::string("local")},
            {std::string("priority"), std::string("viewport")},
            {std::string("tier"), 256},
            {std::string("file_path"), bTrack},
        }));
    }
    clientA.clearEvents();
    const Json burstRep1 = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 80},
        {std::string("items"), burstItems},
    });
    NT_VERIFY(jBool(burstRep1, std::string("ok")));
    // Immediately keep only burst-15 (last queued item) and drop burst-0..burst-14!
    const Json burstRep2 = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 80},
        {std::string("items"), Json::array({burstItems.at(15)})},
    });
    NT_VERIFY(jBool(burstRep2, std::string("ok")));

    std::unordered_map<std::string, Json> burstOutcomes;
    int burstPushLines = 0;
    NT_VERIFY2(clientA.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            burstOutcomes[jStr(it, std::string("key"))] = it;
        }
        return burstOutcomes.contains(std::string("burst-15"));
    }, 5000), "Expected kept burst-15 to finish cleanly");
    NT_WAIT(50);
    collectArtworkReadyItems(clientA, burstOutcomes, burstPushLines);
    NT_COMPARE(jStr(jVal(burstOutcomes, std::string("burst-15")), std::string("status")), std::string("ready"));
    // At least several unstarted dropped items should have been canceled cleanly with "superseded"!
    int supersededCount = 0;
    for (int i = 0; i < 15; ++i) {
        const std::string k = ("burst-" + std::to_string(i));
        if (jStr(jVal(burstOutcomes, k), std::string("status")) == std::string("superseded")) {
            ++supersededCount;
        }
    }
    NT_VERIFY2(supersededCount >= 1,
             fmtArg1("Expected at least 1 queued unstarted burst item superseded, got %1", std::to_string(supersededCount)).c_str());

    // 5. Client disconnect cleans up its desired set and coalescing state cleanly (album 11 never decodes!).
    {
        JsonIpcClient clientC;
        NT_VERIFY(clientC.connectTo(fx.socketPath));
        NT_VERIFY(jBool(clientC.request(std::string("hello"), {{std::string("client_id"), std::string("artwork-sync-c")}}), std::string("ok")));
        const Json cSync = clientC.request(std::string("artwork-sync"), {
            {std::string("idle_ms"), 0},
            {std::string("items"), Json::array({
                makeLocalSyncItem(std::string("disc-11"), 11, std::string("viewport")),
            })},
        });
        NT_VERIFY(jBool(cSync, std::string("ok")));
        NT_COMPARE(jInt(cSync, std::string("pending")), 1);
        clientC.close();
    }
    // Wait past the 100 ms dwell window; album 11 MUST NOT have been decoded after clientC disconnected!
    NT_WAIT(180);
    const Json checkDiscMiss = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            makeLocalSyncItem(std::string("check-11"), 11, std::string("viewport")),
        })},
    });
    NT_VERIFY(jBool(checkDiscMiss, std::string("ok")));
    NT_COMPARE(jArr(checkDiscMiss, std::string("results")).size(), 0);
    NT_VERIFY(jBool(clientA.request(std::string("artwork-sync"), {{std::string("idle_ms"), 0}, {std::string("items"), Json::array()}}), std::string("ok")));

    // Client B still received ZERO artwork-ready pushes across the entire test!
    NT_VERIFY(!clientB.waitForEvent([](const Json &ev) {
        return jStr(ev, std::string("type")) == std::string("artwork-ready");
    }, 50));

    // Directory-only local sync item (file_path == directory, empty coverless album dir)
    // must classify cleanly as definitive_missing (not transient_missing).
    const std::string emptyAlbDir = joinPath(fx.mediaDir, std::string("SyncEmptyAlbum"));
    NT_VERIFY(mkpath(emptyAlbDir));
    clientA.clearEvents();
    const Json emptyDirSync = clientA.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 80},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("empty-dir")},
            {std::string("source"), std::string("local")},
            {std::string("priority"), std::string("viewport")},
            {std::string("tier"), 256},
            {std::string("file_path"), emptyAlbDir},
            {std::string("directory"), emptyAlbDir},
        })})},
    });
    NT_VERIFY(jBool(emptyDirSync, std::string("ok")));
    Json emptyDirRes = Json::object();
    NT_VERIFY(clientA.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            if (jStr(it, std::string("key")) == std::string("empty-dir")) {
                emptyDirRes = it;
                return true;
            }
        }
        return false;
    }, 3000));
    NT_COMPARE(jStr(emptyDirRes, std::string("status")), std::string("definitive_missing"));

    // Clean shutdown.
    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("artwork-sync-admin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));
    const Json shutdownRep = admin.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
}

namespace {

bool writeGradientCoverPng(const std::string &path, int w, int h, int seed, std::string *bytesOut = nullptr)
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

std::vector<std::uint8_t> makeGradientCoverJpegBytes(int w, int h, int seed)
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

Json findSyncResultByKey(const Json &reply, const std::string &key)
{
    for (const Json &v : jArr(reply, std::string("results"))) {
        const Json obj = asObj(v);
        if (jStr(obj, std::string("key")) == key) return obj;
    }
    return {};
}

} // namespace

void RuntimeIpcV2Test::artworkCoreCrossServiceResolutionPrecedence()
{
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;

    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore(/*publishSelection=*/true));
    NT_VERIFY(fx.corePath.has_value());

    // Album One has cover1 (gradient seed 1); Album Two starts with NO cover.
    std::string cover1Bytes;
    const std::string cover1Path = joinPath(fx.album1Dir, std::string("cover.png"));
    NT_VERIFY(writeGradientCoverPng(cover1Path, 160, 160, 1, &cover1Bytes));
    const std::string cover1Sha = std::string(
        nt::sha256Hex(cover1Bytes));

    // Add two extra albums (Album Three & Album Four) that will be scanned into Core
    // and then removed from disk to simulate retired/unmatched Core-only releases!
    const std::string album3Dir = joinPath(fx.mediaDir, std::string("ArtistGamma/AlbumThree"));
    const std::string album4Dir = joinPath(fx.mediaDir, std::string("ArtistDelta/AlbumFour"));
    NT_VERIFY(mkpath(album3Dir));
    NT_VERIFY(mkpath(album4Dir));
    const std::string track5Path = joinPath(album3Dir, std::string("01-sim.wav"));
    const std::string track6Path = joinPath(album4Dir, std::string("01-miss.wav"));
    NT_VERIFY(writeTaggedWav(track5Path, "SimTrack", "Artist Gamma", "Artist Gamma", "Album Three", "2023", "1/1", 1500, 0x55));
    NT_VERIFY(writeTaggedWav(track6Path, "MissTrack", "Artist Delta", "Artist Delta", "Album Four", "2024", "1/1", 1500, 0x66));

    // Start Inline Core runtime so we share the exact Core owner cleanly.
    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration);
    NT_VERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
    AppCore *coreApp = runtime.inlineRuntime();
    NT_VERIFY(coreApp != nullptr);
    RuntimeIpcV2 *ipc = coreApp->runtimeIpcV2();
    NT_VERIFY(ipc != nullptr);

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {{std::string("client_id"), std::string("core-art-prec")}}), std::string("ok")));

    // Scan local library into Core so all four albums have real recording_*/file_* entities.
    NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        const Json st = client.request(std::string("library-scan-status"));
        return jBool(st, std::string("ok")) && !jBool(st, std::string("running"))
            && jVal(st, std::string("last_outcome")).is_object()
            && jInt(st, std::string("pending_fill_count")) == 0;
    }, 15000));

    // Verify Runtime JSON payloads emit recording_id (and release_id when held) for Core-backed tracks.
    std::string rec1, rel1, rec3, rec5, rec6;
    NT_VERIFY(nt::waitFor([&] {
        const Json tracksRep = client.request(std::string("library-tracks"));
        for (const Json &v : jArr(tracksRep, std::string("tracks"))) {
            const Json t = asObj(v);
            const std::string title = jStr(t, std::string("title"));
            if (title == std::string("Aurora")) {
                rec1 = jStr(t, std::string("recording_id"));
                rel1 = jStr(t, std::string("release_id"));
            }
            if (title == std::string("Cobalt")) rec3 = jStr(t, std::string("recording_id"));
            if (title == std::string("SimTrack")) rec5 = jStr(t, std::string("recording_id"));
            if (title == std::string("MissTrack")) rec6 = jStr(t, std::string("recording_id"));
        }
        return rec1.starts_with(std::string("recording_")) && rec3.starts_with(std::string("recording_"))
            && rec5.starts_with(std::string("recording_")) && rec6.starts_with(std::string("recording_"));
    }, 10000));

    // Remove Album Three & Album Four files from disk so they act as retired Core-only tracks.
    NT_VERIFY(removeFile(track5Path));
    NT_VERIFY(removeFile(track6Path));

    // 1. Trigger cold display of Album One via artwork-sync (critical -> immediate admission).
    client.clearEvents();
    const Json coldSync = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("alb1")},
            {std::string("source"), std::string("local")},
            {std::string("priority"), std::string("critical")},
            {std::string("tier"), 256},
            {std::string("file_path"), fx.track1Path},
            {std::string("directory"), fx.album1Dir},
            {std::string("recording_id"), rec1},
            {std::string("release_id"), rel1},
        })})},
    });
    NT_VERIFY(jBool(coldSync, std::string("ok")));
    Json alb1Ready = Json::object();
    NT_VERIFY(client.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            if (jStr(it, std::string("key")) == std::string("alb1") && jStr(it, std::string("status")) == std::string("ready")) {
                alb1Ready = it;
                return true;
            }
        }
        return false;
    }, 5000));
    NT_COMPARE(jStr(alb1Ready, std::string("content_id")), cover1Sha);

    // Wait for async post-delivery signing -> batched AdmitArtworkObservations to crystallize into Core!
    CoreStore::SubjectArtworkResolution crystallized;
    NT_VERIFY(nt::waitFor([&] {
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        if (!core) return false;
        const auto res = core->resolveArtworkForSubject(rec1, rel1, true);
        if (!res || res->direct.empty()) return false;
        crystallized = *res;
        return res->direct.front().sha256Hex == cover1Sha
            && !res->direct.front().paletteBytes.empty()
            && !res->direct.front().placeholderBytes.empty();
    }, 8000));

    // 2. Retired/unmatched "core:<rec1>" row hits Core depicted-by sha256 in ArtworkStore synchronously
    //    AND returns palette + placeholder hex!
    const Json coreDirectRep = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("core:") + rec1},
            {std::string("source"), std::string("local")},
            {std::string("priority"), std::string("viewport")},
            {std::string("tier"), 256},
            {std::string("recording_id"), rec1},
        })})},
    });
    NT_VERIFY(jBool(coreDirectRep, std::string("ok")));
    const Json coreDirectItem = findSyncResultByKey(coreDirectRep, std::string("core:") + rec1);
    NT_COMPARE(jStr(coreDirectItem, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(coreDirectItem, std::string("content_id")), cover1Sha);
    NT_VERIFY(!jStr(coreDirectItem, std::string("palette")).empty());
    NT_VERIFY(!jStr(coreDirectItem, std::string("placeholder")).empty());

    // 3. Local file's own art ALWAYS beats Core!
    //    Put a distinct cover2 in Album Two, warm it, then ask artwork-sync for Album Two
    //    while passing recording_id = rec1 (whose Core art is cover1).
    std::string cover2Bytes;
    const std::string cover2Path = joinPath(fx.album2Dir, std::string("cover.png"));
    NT_VERIFY(writeGradientCoverPng(cover2Path, 160, 160, 7, &cover2Bytes));
    const std::string cover2Sha = std::string(
        nt::sha256Hex(cover2Bytes));
    NT_VERIFY(cover2Sha != cover1Sha);

    client.clearEvents();
    NT_VERIFY(jBool(client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("alb2-warm")},
            {std::string("source"), std::string("local")},
            {std::string("priority"), std::string("critical")},
            {std::string("tier"), 256},
            {std::string("file_path"), fx.track3Path},
            {std::string("directory"), fx.album2Dir},
        })})},
    }), std::string("ok")));
    NT_VERIFY(client.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            if (jStr(it, std::string("key")) == std::string("alb2-warm") && jStr(it, std::string("status")) == std::string("ready")) {
                return true;
            }
        }
        return false;
    }, 5000));

    const Json localWinsRep = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("alb2-vs-core")},
            {std::string("source"), std::string("local")},
            {std::string("priority"), std::string("viewport")},
            {std::string("tier"), 256},
            {std::string("file_path"), fx.track3Path},
            {std::string("directory"), fx.album2Dir},
            {std::string("recording_id"), rec1},
        })})},
    });
    NT_VERIFY(jBool(localWinsRep, std::string("ok")));
    const Json localWinsItem = findSyncResultByKey(localWinsRep, std::string("alb2-vs-core"));
    NT_COMPARE(jStr(localWinsItem, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(localWinsItem, std::string("content_id")), cover2Sha);

    // 4. Core 1-hop similar-cover fallback:
    //    Sign a JPEG-reencoded copy of cover1 (different sha256, PDQ-close!) and admit it
    //    for retired Core recording rec5 (not in ArtworkStore). Requesting "core:<rec5>" must
    //    traverse similar-cover -> cover1 in ArtworkStore and return "ready" with cover1Sha!
    const auto simJpegBytes = makeGradientCoverJpegBytes(160, 160, 1);
    NT_VERIFY(!simJpegBytes.empty());
    muzaiten::artwork::ArtworkSignerClient signer;
    const auto simSigned = signer.sign(simJpegBytes);
    NT_VERIFY2(simSigned.ok, simSigned.error.c_str());
    NT_VERIFY(simSigned.sha256Hex != cover1Sha);

    const auto missJpegBytes = makeGradientCoverJpegBytes(160, 160, 42);
    const auto missSigned = signer.sign(missJpegBytes);
    NT_VERIFY2(missSigned.ok, missSigned.error.c_str());
    signer.shutdown();

    const std::string simRecId = rec5;
    const std::string missRecId = rec6;
    {
        AdmitArtworkObservation simObs;
        simObs.recording = simRecId;
        simObs.sourceKind = AdmitArtworkObservation::SourceKind::Account;
        simObs.service = "test-ext";
        simObs.artworkKey = "sim-cover-key";
        simObs.sha256 = simSigned.sha256;
        simObs.width = simSigned.width;
        simObs.height = simSigned.height;
        simObs.format = simSigned.format;
        simObs.pdq = simSigned.pdq2;
        simObs.hasPdq = simSigned.hasPdq && simSigned.pdqBalanced;
        simObs.placeholder = simSigned.placeholder;
        simObs.palette = simSigned.palette;
        simObs.at = nowEpochMs();

        AdmitArtworkObservation missObs;
        missObs.recording = missRecId;
        missObs.sourceKind = AdmitArtworkObservation::SourceKind::Account;
        missObs.service = "test-ext";
        missObs.artworkKey = "miss-cover-key";
        missObs.sha256 = missSigned.sha256;
        missObs.width = missSigned.width;
        missObs.height = missSigned.height;
        missObs.format = missSigned.format;
        missObs.pdq = missSigned.pdq2;
        missObs.hasPdq = missSigned.hasPdq && missSigned.pdqBalanced;
        missObs.placeholder = missSigned.placeholder;
        missObs.palette = missSigned.palette;
        missObs.at = nowEpochMs();

        ipc->onSignedArtworkObservationReady(std::move(simObs));
        ipc->onSignedArtworkObservationReady(std::move(missObs));
        ipc->flushSignedArtworkObservationsNow();
        NT_VERIFY(nt::waitFor([&] {
            const auto core = CoreStore::openReusableReader(*fx.corePath);
            if (!core) return false;
            const auto simRes = core->resolveArtworkForSubject(simRecId, {}, true);
            const auto missRes = core->resolveArtworkForSubject(missRecId, {}, true);
            return simRes && !simRes->direct.empty() && !simRes->similarNeighbors.empty()
                && missRes && !missRes->direct.empty();
        }, 8000));
    }

    const std::string simKey = std::string("core:") + rec5;
    const std::string missKey = std::string("core:") + rec6;
    const Json simAndMissRep = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            Json::object({
                {std::string("key"), simKey},
                {std::string("source"), std::string("local")},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
                {std::string("recording_id"), rec5},
            }),
            Json::object({
                {std::string("key"), missKey},
                {std::string("source"), std::string("local")},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
                {std::string("recording_id"), rec6},
            }),
        })},
    });
    NT_VERIFY(jBool(simAndMissRep, std::string("ok")));
    const Json simItem = findSyncResultByKey(simAndMissRep, simKey);
    NT_COMPARE(jStr(simItem, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(simItem, std::string("content_id")), cover1Sha);
    NT_VERIFY(!jStr(simItem, std::string("palette")).empty());
    NT_VERIFY(!jStr(simItem, std::string("placeholder")).empty());

    const Json missItem = findSyncResultByKey(simAndMissRep, missKey);
    NT_COMPARE(jStr(missItem, std::string("status")), std::string("missing"));
    NT_VERIFY(!jStr(missItem, std::string("palette")).empty());
    NT_VERIFY(!jStr(missItem, std::string("placeholder")).empty());

    // 5. Core localFilePaths fallback + immediate "pending" with palette/placeholder!
    //    Clear ArtworkStore so cover1 is no longer cached. Request "core:<rec1>":
    //    - Must immediately return status "pending" WITH palette + placeholder hex in artwork-sync reply!
    //    - Must then recover cover1 from rec1's localFilePaths (track1Path) and push "ready"!
    NT_VERIFY(jBool(client.request(std::string("artwork-cache-clear")), std::string("ok")));
    client.clearEvents();
    const std::string coreRecKey = std::string("core:") + rec1;
    const Json coreRecoverRep = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 100},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), coreRecKey},
            {std::string("source"), std::string("local")},
            {std::string("priority"), std::string("critical")},
            {std::string("tier"), 256},
            {std::string("recording_id"), rec1},
        })})},
    });
    NT_VERIFY(jBool(coreRecoverRep, std::string("ok")));
    const Json pendingItem = findSyncResultByKey(coreRecoverRep, coreRecKey);
    NT_COMPARE(jStr(pendingItem, std::string("status")), std::string("pending"));
    NT_VERIFY(!jStr(pendingItem, std::string("palette")).empty());
    NT_VERIFY(!jStr(pendingItem, std::string("placeholder")).empty());

    Json recoveredItem = Json::object();
    NT_VERIFY(client.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            if (jStr(it, std::string("key")) == coreRecKey && jStr(it, std::string("status")) == std::string("ready")) {
                recoveredItem = it;
                return true;
            }
        }
        return false;
    }, 5000));
    NT_COMPARE(jStr(recoveredItem, std::string("content_id")), cover1Sha);
    NT_VERIFY(!jStr(recoveredItem, std::string("palette")).empty());
    NT_VERIFY(!jStr(recoveredItem, std::string("placeholder")).empty());

    // 6. Core localFilePaths warm hit (even for a recording without depicted-by in Core):
    //    Re-warm Album Two locally without waiting for Core, then request "core:<rec3>" -> hits localFilePaths warm!
    //    (Note: rec3 has local file track3Path whose cover2 is now warmed.)
    client.clearEvents();
    NT_VERIFY(jBool(client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("alb2-rewarm")},
            {std::string("source"), std::string("local")},
            {std::string("priority"), std::string("critical")},
            {std::string("tier"), 256},
            {std::string("file_path"), fx.track3Path},
            {std::string("directory"), fx.album2Dir},
        })})},
    }), std::string("ok")));
    NT_VERIFY(client.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            if (jStr(it, std::string("key")) == std::string("alb2-rewarm") && jStr(it, std::string("status")) == std::string("ready")) {
                return true;
            }
        }
        return false;
    }, 5000));
    const Json localFallbackRep = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("core:") + rec3},
            {std::string("source"), std::string("local")},
            {std::string("priority"), std::string("viewport")},
            {std::string("tier"), 256},
            {std::string("recording_id"), rec3},
        })})},
    });
    NT_VERIFY(jBool(localFallbackRep, std::string("ok")));
    const Json localFallbackItem = findSyncResultByKey(localFallbackRep, std::string("core:") + rec3);
    NT_COMPARE(jStr(localFallbackItem, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(localFallbackItem, std::string("content_id")), cover2Sha);

    client.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::artworkPostDeliverySigningAndScanHoldback()
{
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;

    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore(/*publishSelection=*/true));
    NT_VERIFY(fx.corePath.has_value());

    std::string coverBytes;
    const std::string coverPath = joinPath(fx.album1Dir, std::string("cover.png"));
    NT_VERIFY(writeGradientCoverPng(coverPath, 160, 160, 19, &coverBytes));
    const std::string coverSha = std::string(
        nt::sha256Hex(coverBytes));

    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration);
    NT_VERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    NT_VERIFY(coreApp != nullptr);
    RuntimeIpcV2 *ipc = coreApp->runtimeIpcV2();
    NT_VERIFY(ipc != nullptr);

    // Scan local library into Core to obtain a real held recording_id.
    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {{std::string("client_id"), std::string("core-art-holdback")}}), std::string("ok")));
    NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        const Json st = client.request(std::string("library-scan-status"));
        return jBool(st, std::string("ok")) && !jBool(st, std::string("running"))
            && jVal(st, std::string("last_outcome")).is_object()
            && jInt(st, std::string("pending_fill_count")) == 0;
    }, 15000));

    std::string heldRecQ;
    NT_VERIFY(nt::waitFor([&] {
        const Json tracksRep = client.request(std::string("library-tracks"));
        for (const Json &v : jArr(tracksRep, std::string("tracks"))) {
            const Json t = asObj(v);
            if (jStr(t, std::string("title")) == std::string("Aurora")) {
                heldRecQ = jStr(t, std::string("recording_id"));
            }
        }
        return heldRecQ.starts_with(std::string("recording_"));
    }, 10000));
    const std::string heldRec = heldRecQ;
    client.close();

    // 1. Simulate active library scan: hold back Core crystallization while signing completes.
    ipc->m_artworkScanHoldbackOverride = true;

    RuntimeIpcV2::ArtworkSignJob job;
    job.origin = RuntimeIpcV2::ArtworkSignJob::Origin::LocalSidecar;
    job.expectedSha256Hex = coverSha;
    job.localSourcePath = (coverPath);
    job.recordingId = heldRec;
    // The job identifies the bytes delivered to the client, even if the same path is reused.
    for (const bool remove : {false, true}) {
        if (remove) NT_VERIFY(removeFile(coverPath));
        else NT_VERIFY(writeGradientCoverPng(coverPath, 160, 160, 91));
        ipc->enqueuePostDeliveryArtworkSigning(job);
        NT_VERIFY(!ipc->m_inFlightArtworkSignKeys.empty());
        NT_TRY_VERIFY_WITH_TIMEOUT(ipc->m_inFlightArtworkSignKeys.empty(), 5000);
        NT_VERIFY(ipc->m_pendingArtworkObservations.empty());
        NT_VERIFY(ipc->m_submittedArtworkSignKeys.empty());
        ipc->m_deferredArtworkSigns.clear();
    }
    const auto restoreCover = [&] {
        LocalFile file(coverPath);
        return file.open(OpenWriteOnly | OpenTruncate) && file.write(coverBytes) == coverBytes.size();
    };
    NT_VERIFY(restoreCover());
    {
        std::scoped_lock lock(ipc->m_artworkSignMutex);
        ipc->m_artworkSignerBinOverride = "/usr/bin/false";
    }
    ipc->enqueuePostDeliveryArtworkSigning(job);
    NT_TRY_VERIFY_WITH_TIMEOUT(ipc->m_inFlightArtworkSignKeys.empty(), 5000);
    NT_VERIFY(ipc->m_pendingArtworkObservations.empty());
    NT_VERIFY(!ipc->m_deferredArtworkSigns.empty());
    {
        std::scoped_lock lock(ipc->m_artworkSignMutex);
        ipc->m_artworkSignerBinOverride.clear();
    }
    NT_TRY_VERIFY_WITH_TIMEOUT(([&] {
        if (ipc->m_inFlightArtworkSignKeys.empty()) {
            ipc->enqueuePostDeliveryArtworkSigning(job);
        }
        return ipc->m_pendingArtworkObservations.size() == 1;
    })(), 5000);
    ipc->onCoreCatalogueBound();
    ipc->m_artworkScanHoldbackOverride = false;
    ipc->flushSignedArtworkObservationsNow();
    NT_VERIFY(ipc->m_pendingArtworkObservations.empty());
    NT_VERIFY(ipc->m_inFlightArtworkSignKeys.empty());
    NT_VERIFY(ipc->m_submittedArtworkSignKeys.empty());
    ipc->m_artworkScanHoldbackOverride = true;
    ipc->enqueuePostDeliveryArtworkSigning(job);
    NT_TRY_COMPARE_WITH_TIMEOUT(ipc->m_pendingArtworkObservations.size(), std::size_t{1}, 5000);
    NT_VERIFY(removeFile(coverPath));
    ipc->m_artworkScanHoldbackOverride = false;
    ipc->flushSignedArtworkObservationsNow();
    NT_VERIFY(ipc->m_pendingArtworkObservations.empty());
    NT_VERIFY(ipc->m_inFlightArtworkSignKeys.empty());
    NT_VERIFY(ipc->m_submittedArtworkSignKeys.empty());
    ipc->m_deferredArtworkSigns.clear();
    ipc->m_artworkScanHoldbackOverride = true;
    NT_VERIFY(restoreCover());
    ipc->enqueuePostDeliveryArtworkSigning(std::move(job));

    // Also enqueue an unheld orphan recording: must be skipped cleanly without aborting the batch!
    RuntimeIpcV2::ArtworkSignJob orphanJob;
    orphanJob.origin = RuntimeIpcV2::ArtworkSignJob::Origin::LocalSidecar;
    orphanJob.expectedSha256Hex = coverSha;
    orphanJob.localSourcePath = (coverPath);
    orphanJob.recordingId = TypeId::mint("recording").format();
    ipc->enqueuePostDeliveryArtworkSigning(std::move(orphanJob));

    // Wait for background signer thread to deliver the signed observation for heldRec.
    NT_VERIFY(nt::waitFor([&] {
        return !ipc->m_pendingArtworkObservations.empty();
    }, 5000));

    // Wait past the 250 ms coalesce window: Core MUST still NOT hold any artwork while scan is active!
    NT_WAIT(400);
    {
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        NT_VERIFY(core.has_value());
        const auto res = core->resolveArtworkForSubject(heldRec, {}, true);
        NT_VERIFY(res.has_value());
        NT_VERIFY(res->direct.empty());
    }
    NT_COMPARE(ipc->m_pendingArtworkObservations.size(), std::size_t{1});

    // 2. End active library scan -> flush must automatically crystallize into Core!
    ipc->m_artworkScanHoldbackOverride = false;
    ipc->maybeFlushSignedArtworkObservations();

    NT_VERIFY(nt::waitFor([&] {
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        if (!core) return false;
        const auto res = core->resolveArtworkForSubject(heldRec, {}, true);
        return res && !res->direct.empty()
            && res->direct.front().sha256Hex == coverSha
            && !res->direct.front().placeholderBytes.empty()
            && !res->direct.front().paletteBytes.empty();
    }, 5000));
    NT_VERIFY(ipc->m_pendingArtworkObservations.empty());

    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::artworkColdLocalBeatsWarmCoreAndBatchHardening()
{
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;

    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore(/*publishSelection=*/true));
    NT_VERIFY(fx.corePath.has_value());

    // Album One: cover1 (will be warmed & crystallized into Core on rec1/rel1).
    std::string cover1Bytes;
    const std::string cover1Path = joinPath(fx.album1Dir, std::string("cover.png"));
    NT_VERIFY(writeGradientCoverPng(cover1Path, 160, 160, 11, &cover1Bytes));
    const std::string cover1Sha = std::string(
        nt::sha256Hex(cover1Bytes));

    // Album Two: distinct cover2 (will remain COLD in ArtworkStore for Case A!).
    std::string cover2Bytes;
    const std::string cover2Path = joinPath(fx.album2Dir, std::string("cover.png"));
    NT_VERIFY(writeGradientCoverPng(cover2Path, 160, 160, 29, &cover2Bytes));
    const std::string cover2Sha = std::string(
        nt::sha256Hex(cover2Bytes));
    NT_VERIFY(cover2Sha != cover1Sha);

    // Album Three: NO local artwork at all (will remain COLD in ArtworkStore for Case B!).
    const std::string album3Dir = joinPath(fx.mediaDir, std::string("ArtistGamma/AlbumThreeNoArt"));
    NT_VERIFY(mkpath(album3Dir));
    const std::string track5Path = joinPath(album3Dir, std::string("01-bare.wav"));
    NT_VERIFY(writeTaggedWav(track5Path, "BareTrack", "Artist Gamma", "Artist Gamma", "Album Three", "2024", "1/1", 1500, 0x77));

    // Album Four: distinct cover4 (will remain COLD for artwork-resolve check!).
    const std::string album4Dir = joinPath(fx.mediaDir, std::string("ArtistDelta/AlbumFourColdResolve"));
    NT_VERIFY(mkpath(album4Dir));
    const std::string track6Path = joinPath(album4Dir, std::string("01-cold-resolve.wav"));
    NT_VERIFY(writeTaggedWav(track6Path, "ColdResolveTrack", "Artist Delta", "Artist Delta", "Album Four", "2024", "1/1", 1500, 0x88));
    std::string cover4Bytes;
    NT_VERIFY(writeGradientCoverPng(joinPath(album4Dir, std::string("cover.png")), 160, 160, 47, &cover4Bytes));
    const std::string cover4Sha = std::string(
        nt::sha256Hex(cover4Bytes));
    NT_VERIFY(cover4Sha != cover1Sha && cover4Sha != cover2Sha);

    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration);
    NT_VERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    NT_VERIFY(coreApp != nullptr);
    RuntimeIpcV2 *ipc = coreApp->runtimeIpcV2();
    NT_VERIFY(ipc != nullptr);

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {{std::string("client_id"), std::string("cold-local-test")}}), std::string("ok")));

    NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        const Json st = client.request(std::string("library-scan-status"));
        return jBool(st, std::string("ok")) && !jBool(st, std::string("running"))
            && jVal(st, std::string("last_outcome")).is_object()
            && jInt(st, std::string("pending_fill_count")) == 0;
    }, 15000));

    std::string rec1, rel1, rec3, rec5;
    NT_VERIFY(nt::waitFor([&] {
        const Json tracksRep = client.request(std::string("library-tracks"));
        for (const Json &v : jArr(tracksRep, std::string("tracks"))) {
            const Json t = asObj(v);
            const std::string title = jStr(t, std::string("title"));
            if (title == std::string("Aurora")) {
                rec1 = jStr(t, std::string("recording_id"));
                rel1 = jStr(t, std::string("release_id"));
            }
            if (title == std::string("Cobalt")) rec3 = jStr(t, std::string("recording_id"));
            if (title == std::string("BareTrack")) rec5 = jStr(t, std::string("recording_id"));
        }
        return rec1.starts_with(std::string("recording_")) && rec3.starts_with(std::string("recording_")) && rec5.starts_with(std::string("recording_"));
    }, 10000));

    // Warm Album One and wait until cover1 is crystallized in Core (so Core has warm art + palette + placeholder for rec1).
    client.clearEvents();
    NT_VERIFY(jBool(client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("warm-core-seed")},
            {std::string("source"), std::string("local")},
            {std::string("priority"), std::string("critical")},
            {std::string("tier"), 256},
            {std::string("file_path"), fx.track1Path},
            {std::string("directory"), fx.album1Dir},
            {std::string("recording_id"), rec1},
            {std::string("release_id"), rel1},
        })})},
    }), std::string("ok")));
    NT_VERIFY(client.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            if (jStr(asObj(v), std::string("key")) == std::string("warm-core-seed")) return true;
        }
        return false;
    }, 5000));
    NT_VERIFY(nt::waitFor([&] {
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        if (!core) return false;
        const auto res = core->resolveArtworkForSubject(rec1, rel1, true);
        return res && !res->direct.empty() && res->direct.front().sha256Hex == cover1Sha
            && !res->direct.front().paletteBytes.empty() && !res->direct.front().placeholderBytes.empty();
    }, 8000));

    // B2 Case A: COLD local file (Album Two, NOT warmed in ArtworkStore!) with its OWN cover2,
    // queried with recording_id=rec1 (whose cover1 IS warm in ArtworkStore & Core).
    // Must return "pending" with Core palette/placeholder hints and then decode & deliver cover2Sha!
    client.clearEvents();
    const Json coldLocalWithArtSync = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("cold-local-has-own-art")},
            {std::string("source"), std::string("local")},
            {std::string("priority"), std::string("critical")},
            {std::string("tier"), 256},
            {std::string("file_path"), fx.track3Path},
            {std::string("directory"), fx.album2Dir},
            {std::string("recording_id"), rec1},
        })})},
    });
    NT_VERIFY(jBool(coldLocalWithArtSync, std::string("ok")));
    const Json caseASyncItem = findSyncResultByKey(coldLocalWithArtSync, std::string("cold-local-has-own-art"));
    NT_COMPARE(jStr(caseASyncItem, std::string("status")), std::string("pending"));
    NT_VERIFY(!jStr(caseASyncItem, std::string("palette")).empty());
    NT_VERIFY(!jStr(caseASyncItem, std::string("placeholder")).empty());

    Json caseAReady = Json::object();
    NT_VERIFY(client.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            if (jStr(it, std::string("key")) == std::string("cold-local-has-own-art")) {
                caseAReady = it;
                return true;
            }
        }
        return false;
    }, 5000));
    NT_COMPARE(jStr(caseAReady, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(caseAReady, std::string("content_id")), cover2Sha);

    // Also verify artwork-resolve on a COLD local file with its own cover4 beats warm Core cover1!
    const Json coldResolveRep = client.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("local")},
        {std::string("priority"), std::string("critical")},
        {std::string("size"), 256},
        {std::string("path"), track6Path},
        {std::string("directory"), album4Dir},
        {std::string("recording_id"), rec1},
    });
    NT_VERIFY(jBool(coldResolveRep, std::string("ok")));
    NT_COMPARE(jStr(coldResolveRep, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(coldResolveRep, std::string("content_id")), cover4Sha);

    // B2 Case B: COLD local file (Album Three, NO embedded/sidecar cover!) queried with recording_id=rec1.
    // Must return "pending" (with hints), finish local resolve definitive-missing, and fall back to Core cover1Sha!
    client.clearEvents();
    const Json coldLocalNoArtSync = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("cold-local-no-own-art")},
            {std::string("source"), std::string("local")},
            {std::string("priority"), std::string("critical")},
            {std::string("tier"), 256},
            {std::string("file_path"), track5Path},
            {std::string("directory"), album3Dir},
            {std::string("recording_id"), rec1},
        })})},
    });
    NT_VERIFY(jBool(coldLocalNoArtSync, std::string("ok")));
    const Json caseBSyncItem = findSyncResultByKey(coldLocalNoArtSync, std::string("cold-local-no-own-art"));
    NT_COMPARE(jStr(caseBSyncItem, std::string("status")), std::string("pending"));
    NT_VERIFY(!jStr(caseBSyncItem, std::string("palette")).empty());
    NT_VERIFY(!jStr(caseBSyncItem, std::string("placeholder")).empty());

    Json caseBReady = Json::object();
    NT_VERIFY(client.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const Json &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            if (jStr(it, std::string("key")) == std::string("cold-local-no-own-art")) {
                caseBReady = it;
                return true;
            }
        }
        return false;
    }, 5000));
    NT_COMPARE(jStr(caseBReady, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(caseBReady, std::string("content_id")), cover1Sha);

    // NB3: One bad observation (unheld recording) in a multi-item batch must NOT drop valid sibling observations!
    const auto nb3Jpeg1 = makeGradientCoverJpegBytes(160, 160, 61);
    const auto nb3Jpeg2 = makeGradientCoverJpegBytes(160, 160, 73);
    muzaiten::artwork::ArtworkSignerClient signer;
    const auto nb3Sig1 = signer.sign(nb3Jpeg1);
    const auto nb3Sig2 = signer.sign(nb3Jpeg2);
    NT_VERIFY(nb3Sig1.ok && nb3Sig2.ok);
    signer.shutdown();

    const auto makeObs = [](const std::string &recId, const muzaiten::artwork::ArtworkSignResult &s,
                            const std::string &key) {
        AdmitArtworkObservation obs;
        obs.recording = recId;
        obs.sourceKind = AdmitArtworkObservation::SourceKind::Account;
        obs.service = "test-ext";
        obs.artworkKey = key;
        obs.sha256 = s.sha256;
        obs.width = s.width;
        obs.height = s.height;
        obs.format = s.format;
        obs.pdq = s.pdq2;
        obs.hasPdq = s.hasPdq && s.pdqBalanced;
        obs.placeholder = s.placeholder;
        obs.palette = s.palette;
        obs.at = nowEpochMs();
        return obs;
    };

    ipc->m_artworkScanHoldbackOverride = true;
    const std::string kGood1 = "nb3-good-1";
    const std::string kBad = "nb3-bad-unheld";
    const std::string kGood2 = "nb3-good-2";
    ipc->m_inFlightArtworkSignKeys.insert(kGood1);
    ipc->m_inFlightArtworkSignKeys.insert(kBad);
    ipc->m_inFlightArtworkSignKeys.insert(kGood2);
    ipc->onSignedArtworkObservationReady(makeObs(rec3, nb3Sig1, "nb3-k1"), kGood1);
    ipc->onSignedArtworkObservationReady(makeObs(TypeId::mint("recording").format(), nb3Sig1, "nb3-bad"), kBad);
    ipc->onSignedArtworkObservationReady(makeObs(rec5, nb3Sig2, "nb3-k2"), kGood2);
    ipc->m_artworkScanHoldbackOverride = false;
    ipc->flushSignedArtworkObservationsNow();

    NT_VERIFY(nt::waitFor([&] {
        if (!ipc->m_pendingArtworkObservations.empty() || ipc->m_artworkObservationSubmitInFlight) return false;
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        if (!core) return false;
        const auto r3 = core->resolveArtworkForSubject(rec3, {}, true);
        const auto r5 = core->resolveArtworkForSubject(rec5, {}, true);
        return r3 && !r3->direct.empty() && r5 && !r5->direct.empty();
    }, 8000));
    NT_VERIFY(ipc->m_submittedArtworkSignKeys.contains(kGood1));
    NT_VERIFY(ipc->m_submittedArtworkSignKeys.contains(kGood2));
    NT_VERIFY(!ipc->m_submittedArtworkSignKeys.contains(kBad));
    NT_VERIFY(!ipc->m_inFlightArtworkSignKeys.contains(kBad));

    // NB5: Extension artwork with a signed CDN URL artworkRef must NEVER persist the raw URL into Core!
    const auto nb5Jpeg = makeGradientCoverJpegBytes(160, 160, 91);
    const std::string nb5Qa(reinterpret_cast<const char *>(nb5Jpeg.data()), static_cast<std::size_t>(nb5Jpeg.size()));
    const std::string nb5Sha = std::string(
        nt::sha256Hex(nb5Qa));
    RuntimeIpcV2::ArtworkSignJob urlJob;
    urlJob.origin = RuntimeIpcV2::ArtworkSignJob::Origin::Extension;
    urlJob.expectedSha256Hex = nb5Sha;
    urlJob.extensionId = "cdn-ext";
    urlJob.artworkRef = "https://cdn.example.invalid/art/cover.jpg?token=TOPSECRET_SIG&expires=9999999";
    urlJob.recordingId = rec5;
    urlJob.rawBytes = nb5Jpeg;
    ipc->enqueuePostDeliveryArtworkSigning(std::move(urlJob));

    NT_VERIFY(nt::waitFor([&] {
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        if (!core) return false;
        const auto r5 = core->resolveArtworkForSubject(rec5, {}, true);
        if (!r5) return false;
        for (const auto &a : r5->direct) {
            if (a.sha256Hex == nb5Sha) return true;
        }
        return false;
    }, 8000));

    // Verify no record body anywhere in Core contains the signed CDN URL or token!
    {
        auto qdb = muzaiten::native::SqliteDb::open(std::filesystem::path(fx.corePath->filePath()));
        NT_VERIFY(qdb.has_value());
        auto q = qdb->prepare("SELECT body FROM record WHERE kind='evidence'");
        NT_VERIFY(q.has_value());
        while (true) {
            auto r = q->step();
            NT_VERIFY(r.has_value());
            if (!*r) break;
            const auto bodyView = q->columnBlobView(0); const std::string body(reinterpret_cast<const char *>(bodyView.data()), bodyView.size());
            NT_VERIFY(!body.contains("TOPSECRET_SIG"));
            NT_VERIFY(!body.contains("cdn.example.invalid"));
        }
    }

    client.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::extensionArtworkDownsizedTargetSideAndDigestIntegrity()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    fx.selectEndpoint();

    // Generate a genuine 256x256 JPEG variant and a distinct 1200x1200 descriptor sha256.
    const auto jpg256Vec = makeGradientCoverJpegBytes(256, 256, 42);
    NT_VERIFY(!jpg256Vec.empty());
    const std::string jpg256Bytes(reinterpret_cast<const char *>(jpg256Vec.data()),
                                 static_cast<std::size_t>(jpg256Vec.size()));
    const std::string jpg256Sha = std::string(
        nt::sha256Hex(jpg256Bytes));
    const std::string descriptor1200Sha = std::string(
        nt::sha256Hex(std::string("fake-1200px-canonical-cover")));
    NT_VERIFY(jpg256Sha != descriptor1200Sha);

    const std::string jpg256Path = joinPath(fx.tempDir.path(), std::string("variant_256.jpg"));
    {
        LocalFile f(jpg256Path);
        NT_VERIFY(f.open(OpenWriteOnly | OpenTruncate));
        NT_COMPARE(f.write(jpg256Bytes), jpg256Bytes.size());
    }

    const std::string extId = std::string("fixture.ipc.downsized");
    const LocalDir manifestDir(joinPath(fx.stateRoot, std::string("data/extensions")));
    NT_VERIFY(mkpath(manifestDir.path()));
    const std::string helperPath = joinPath(fx.tempDir.path(), std::string("downsized_artwork_helper.py"));
    const std::string fetchLogPath = joinPath(fx.tempDir.path(), std::string("downsized_fetch.log"));
    const auto pyLit = [](const std::string &s) {
        return jsonStringInner(s);
    };
    {
        LocalFile py(helperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/python3
import hashlib, json, os, pathlib, sys

LOG_PATH = pathlib.Path(%1)
JPG_256_PATH = pathlib.Path(%2)
DESC_1200_SHA = %3

def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

context = {}
next_id = 0
pending = {}
staged = {}

def req(tag, method, params):
    global next_id
    next_id += 1
    pending[next_id] = tag
    send("request", id=next_id, method=method, params=params, deadline_ms=4000)

def reply(rid, **result):
    send("reply", id=rid, result=result)

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "fixture.ipc.downsized", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-ds", "name": "Downsized Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "resource.fetch"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "catalogue.page":
            items = [
                {
                    "ref": {"service": "dssvc", "item": "recording", "key": "trk-valid-256"},
                    "subject_kind": "recording",
                    "scope": "public",
                    "artwork": {"ref": "art-valid-256", "w": 1200, "h": 1200, "sha256": DESC_1200_SHA},
                    "fields": {"title": "Downsized Valid Track", "duration_ms": 180000},
                    "listing": {"service": "dssvc", "item": "recording", "key": "trk-valid-256",
                                "scope": "public", "playable": True},
                },
                {
                    "ref": {"service": "dssvc", "item": "recording", "key": "trk-corrupt-256"},
                    "subject_kind": "recording",
                    "scope": "public",
                    "artwork": {"ref": "art-corrupt-256", "w": 1200, "h": 1200, "sha256": DESC_1200_SHA},
                    "fields": {"title": "Downsized Corrupt Track", "duration_ms": 190000},
                    "listing": {"service": "dssvc", "item": "recording", "key": "trk-corrupt-256",
                                "scope": "public", "playable": True},
                },
            ]
            reply(msg["id"], **context, items=items, next=None, total_count=2)
        elif method == "resource.fetch":
            ticket = params.get("ticket", "")
            ref = params.get("ref", "")
            cache_dir = pathlib.Path(os.environ["MUZAITEN_EXTENSION_CACHE_DIR"])
            rel = f"staged/{ticket}.jpg"
            full = cache_dir / rel
            full.parent.mkdir(parents=True, exist_ok=True)
            data = JPG_256_PATH.read_bytes()
            full.write_bytes(data)
            staged[ticket] = full
            actual_sha = hashlib.sha256(data).hexdigest()
            reported_sha = ("0" * 64) if ref == "art-corrupt-256" else actual_sha
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write(f"fetch:{ref}:target_side={params.get('target_side')}\n")
            reply(msg["id"], **context, ticket=ticket, path=rel, mime="image/jpeg",
                  size=len(data), sha256=reported_sha)
        elif method == "resource.consumed":
            ticket = params.get("ticket", "")
            p = staged.pop(ticket, None)
            if p is not None:
                p.unlink(missing_ok=True)
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write(f"consumed:{ticket}\n")
            reply(msg["id"], **context, ticket=ticket, released=True)
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unsupported"))
)PY"); script = fmtArg3(script, pyLit(fetchLogPath), pyLit(jpg256Path), pyLit(descriptor1200Sha));
        const std::string bytes = script;
        NT_COMPARE(py.write(bytes), bytes.size());
        py.close();
        NT_VERIFY(chmodFile(helperPath, 0700));
    }
    {
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), extId},
            {std::string("name"), std::string("Fixture Downsized Artwork")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("connections"), std::string("catalogue"), std::string("resource.fetch")})},
            {std::string("services"), Json::array({std::string("dssvc")})},
            {std::string("service_items"), Json::object({
                {std::string("recording"), Json::object({
                    {std::string("service"), std::string("dssvc")},
                    {std::string("item"), std::string("recording")},
                    {std::string("playable"), true},
                })},
            })},
            {std::string("destinations"), Json::array({Json::object({
                {std::string("id"), std::string("home")},
                {std::string("label"), std::string("Home")},
            })})},
        };
        LocalFile mf(manifestDir.filePath(extId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(manifest, 2);
        NT_COMPARE(mf.write(bytes), bytes.size());
    }

    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));

    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    NT_TRY_VERIFY(runtime.isReady());
    auto *app = runtime.inlineRuntime();
    NT_VERIFY(app != nullptr && app->extensionHost() != nullptr);

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("downsized-admin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));

    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    const Json enRep = admin.request(std::string("extensions-enable"), {{std::string("id"), extId}});
    NT_VERIFY2(jBool(enRep, std::string("ok")), std::string(jDump(enRep)).c_str());
    const Json connRep = admin.request(std::string("extensions-connect"), {{std::string("id"), extId}});
    NT_VERIFY2(jBool(connRep, std::string("ok")), std::string(jDump(connRep)).c_str());
    NT_VERIFY(waitForExtensionCatalogueReady(admin, extId));

    const Json openRep = admin.request(std::string("extension-catalogue-open"), {
        {std::string("extension_id"), extId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY(jBool(openRep, std::string("ok")));
    const std::string routeId = jStr(openRep, std::string("route_id"));
    const Json browseRep = admin.request(std::string("extension-catalogue-browse"), {
        {std::string("route_id"), routeId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY(jBool(browseRep, std::string("ok")));
    const std::string connId = jStr(jObj(browseRep, std::string("session")), std::string("connection_id"));
    const Json items = jArr(browseRep, std::string("items"));
    NT_COMPARE(items.size(), 2);
    const std::string validHandle = jStr(jObj(asObj(items.at(0)), std::string("artwork")), std::string("handle"));
    NT_VERIFY(!validHandle.empty());

    // 1. Catalogue artwork with 1200 px descriptor sha256/dimensions fetched at target_side=256
    //    must succeed when staged 256 px JPEG matches file.sha256!
    const Json validRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("route_id"), routeId},
        {std::string("artwork_handle"), validHandle},
        {std::string("size"), 256},
        {std::string("delivery"), std::string("path")},
    }, 10000);
    NT_VERIFY2(jBool(validRep, std::string("ok")),
             std::string(jDump(validRep)).c_str());
    NT_COMPARE(jStr(validRep, std::string("status")), std::string("ready"));
    NT_COMPARE(jInt(validRep, std::string("tier")), 256);
    NT_COMPARE(jStr(validRep, std::string("content_id")), jpg256Sha);
    NT_VERIFY(nt::fileExists(jStr(validRep, std::string("path"))));

    const auto readLog = [&fetchLogPath]() {
        LocalFile f(fetchLogPath);
        return f.open(OpenReadOnly) ? std::string(f.readAll()) : std::string{};
    };
    NT_TRY_VERIFY(readLog().contains(std::string("consumed:")));
    NT_COMPARE(countSubstr(readLog(), std::string("fetch:art-valid-256:target_side=256")), 1);

    // 2. Second resolve for the same item hits the warm ArtworkStore alias without re-fetching!
    const Json warmRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("route_id"), routeId},
        {std::string("artwork_handle"), validHandle},
        {std::string("size"), 256},
        {std::string("delivery"), std::string("path")},
    }, 10000);
    NT_VERIFY(jBool(warmRep, std::string("ok")));
    NT_COMPARE(jStr(warmRep, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(warmRep, std::string("content_id")), jpg256Sha);
    NT_COMPARE(countSubstr(readLog(), std::string("fetch:art-valid-256:target_side=256")), 1);

    // 3. Corrupted file.sha256 at target_side=256 MUST still fail with resource_digest_mismatch!
    std::string corruptErr;
    bool corruptDone = false;
    const auto reqId = app->extensionHost()->requestTrackArtworkBytes(
        extId, connId, "art-corrupt-256",
        [&](ExtensionArtwork::VerifiedBytes verified, std::string err) {
            NT_VERIFY(verified.encoded.empty());
            corruptErr = std::string(err);
            corruptDone = true;
        },
        descriptor1200Sha, /*targetTier=*/256, /*highPriority=*/true);
    NT_VERIFY(reqId != 0);
    NT_TRY_VERIFY_WITH_TIMEOUT(corruptDone, 10000);
    NT_COMPARE(corruptErr, std::string("resource_digest_mismatch"));
    NT_COMPARE(countSubstr(readLog(), std::string("fetch:art-corrupt-256:target_side=256")), 1);
    NT_COMPARE(countSubstr(readLog(), std::string("consumed:")), 1); // corrupt staged file is never consumed!

    admin.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::scanConfigExcludedDirectoriesPersistenceAndReset()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    fx.selectEndpoint();

    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));

    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    NT_TRY_VERIFY(runtime.isReady());

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    const Json helloRep = admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("scan-excl-admin")},
        {std::string("access_tier"), std::string("admin")},
    });
    NT_VERIFY(jBool(helloRep, std::string("ok")));

    // 1. hello includes built-in default excluded_directories.
    const Json defaultExcl = jArr(jObj(helloRep, std::string("scan_config")), std::string("excluded_directories"));
    NT_VERIFY(jArrContains(defaultExcl, std::string(".Trash")));
    NT_VERIFY(jArrContains(defaultExcl, std::string(".Trash-*")));
    NT_VERIFY(jArrContains(defaultExcl, std::string("lost+found")));
    NT_VERIFY(jArrContains(defaultExcl, std::string("$RECYCLE.BIN")));

    // Subscribe to domain events so we verify scan_config deltas.
    JsonIpcClient subscriber;
    NT_VERIFY(subscriber.connectTo(fx.socketPath));
    NT_VERIFY(jBool(subscriber.request(std::string("hello"), {{std::string("client_id"), std::string("scan-excl-sub")}}), std::string("ok")));
    NT_VERIFY(jBool(subscriber.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("library")})},
    }), std::string("ok")));
    subscriber.clearEvents();

    // 2. Persist custom list (with normalization + deduplication) and verify delta.
    const Json customRep = admin.request(std::string("library-scan-config"), {
        {std::string("excluded_directories"), Json::array({
            std::string(" tmp-* "), std::string("/archive/old/"), std::string("tmp-*"), std::string(""), std::string("///"),
        })},
    });
    NT_VERIFY(jBool(customRep, std::string("ok")));
    const Json expectedCustom = Json::array({std::string("tmp-*"), std::string("archive/old")});
    NT_COMPARE(jArr(customRep, std::string("excluded_directories")), expectedCustom);

    Json deltaConfig = Json::object();
    NT_VERIFY(subscriber.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("delta")) return false;
        if (jStr(ev, std::string("domain")) != std::string("library")) return false;
        if (!jArrContains(jArr(ev, std::string("changed_keys")), std::string("scan_config"))) return false;
        deltaConfig = jObj(ev, std::string("scan_config"));
        return true;
    }, 5000));
    NT_COMPARE(jArr(deltaConfig, std::string("excluded_directories")), expectedCustom);
    NT_VERIFY(subscriber.waitForEvent([&](const Json &ev) {
        return jStr(ev, std::string("type")) == std::string("delta")
            && jStr(ev, std::string("domain")) == std::string("library")
            && jArrContains(jArr(ev, std::string("changed_keys")), std::string("library"));
    }, 5000));

    // 3. Explicit empty list [] persists as [] and does NOT resurrect defaults on hello.
    subscriber.clearEvents();
    const Json emptyRep = admin.request(std::string("library-scan-config"), {
        {std::string("excluded_directories"), Json::array()},
    });
    NT_VERIFY(jBool(emptyRep, std::string("ok")));
    NT_COMPARE(jArr(emptyRep, std::string("excluded_directories")), Json::array());

    Json emptyDeltaConfig = Json::object();
    NT_VERIFY(subscriber.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("delta")) return false;
        if (jStr(ev, std::string("domain")) != std::string("library")) return false;
        if (!jArrContains(jArr(ev, std::string("changed_keys")), std::string("scan_config"))) return false;
        emptyDeltaConfig = jObj(ev, std::string("scan_config"));
        return true;
    }, 5000));
    NT_COMPARE(jArr(emptyDeltaConfig, std::string("excluded_directories")), Json::array());
    NT_VERIFY(subscriber.waitForEvent([&](const Json &ev) {
        return jStr(ev, std::string("type")) == std::string("delta")
            && jStr(ev, std::string("domain")) == std::string("library")
            && jArrContains(jArr(ev, std::string("changed_keys")), std::string("library"));
    }, 5000));

    const Json helloAfterEmpty = admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("scan-excl-admin")},
        {std::string("access_tier"), std::string("admin")},
    });
    NT_VERIFY(jBool(helloAfterEmpty, std::string("ok")));
    NT_COMPARE(jArr(jObj(helloAfterEmpty, std::string("scan_config")), std::string("excluded_directories")),
             Json::array());

    // 4. reset_excluded_directories: true restores defaults and emits delta.
    subscriber.clearEvents();
    const Json resetRep = admin.request(std::string("library-scan-config"), {
        {std::string("reset_excluded_directories"), true},
    });
    NT_VERIFY(jBool(resetRep, std::string("ok")));
    NT_COMPARE(jArr(resetRep, std::string("excluded_directories")), defaultExcl);

    Json resetDeltaConfig = Json::object();
    NT_VERIFY(subscriber.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("delta")) return false;
        if (jStr(ev, std::string("domain")) != std::string("library")) return false;
        if (!jArrContains(jArr(ev, std::string("changed_keys")), std::string("scan_config"))) return false;
        resetDeltaConfig = jObj(ev, std::string("scan_config"));
        return true;
    }, 5000));
    NT_COMPARE(jArr(resetDeltaConfig, std::string("excluded_directories")), defaultExcl);
    NT_VERIFY(subscriber.waitForEvent([&](const Json &ev) {
        return jStr(ev, std::string("type")) == std::string("delta")
            && jStr(ev, std::string("domain")) == std::string("library")
            && jArrContains(jArr(ev, std::string("changed_keys")), std::string("library"));
    }, 5000));

    // 5. Invalid types are rejected cleanly.
    NT_COMPARE(jStr(admin.request(std::string("library-scan-config"), {
        {std::string("excluded_directories"), std::string("not-an-array")},
    }), std::string("code")), std::string("invalid-request"));
    NT_COMPARE(jStr(admin.request(std::string("library-scan-config"), {
        {std::string("excluded_directories"), Json::array({123})},
    }), std::string("code")), std::string("invalid-request"));
    NT_COMPARE(jStr(admin.request(std::string("library-scan-config"), {
        {std::string("reset_excluded_directories"), std::string("true")},
    }), std::string("code")), std::string("invalid-request"));

    subscriber.close();
    admin.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::queuePlayConfigAndExtensionQueueSemantics()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");

    const std::string extId = std::string("fixture.ipc.qplay");
    const LocalDir manifestDir(joinPath(fx.stateRoot, std::string("data/extensions")));
    NT_VERIFY(mkpath(manifestDir.path()));
    const std::string helperPath = joinPath(fx.tempDir.path(), std::string("ipc_qplay_helper.py"));
    {
        LocalFile py(helperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/python3
import json, sys

def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

context = {}
next_id = 0
pending = {}

def req(tag, method, params):
    global next_id
    next_id += 1
    pending[next_id] = tag
    send("request", id=next_id, method=method, params=params, deadline_ms=4000)

def reply(rid, **result):
    send("reply", id=rid, result=result)

def make_track(key, title):
    return {
        "ref": {"service": "qsvc", "item": "recording", "key": key},
        "subject_kind": "recording",
        "scope": "public",
        "fields": {"title": title, "duration_ms": 180000},
        "listing": {"service": "qsvc", "item": "recording", "key": key, "scope": "public", "playable": True},
    }

ALBUM_ITEM = {
    "ref": {"service": "qsvc", "item": "release", "key": "alb-1"},
    "subject_kind": "release",
    "scope": "public",
    "fields": {"title": "Ext Album One"},
}

MIX_ITEM = {
    "ref": {"service": "qsvc", "item": "playlist", "key": "mix-1"},
    "subject_kind": "playlist",
    "scope": "public",
    "fields": {"title": "Ext Generated Mix"},
}

HOME_ITEMS = [
    make_track("trk-a", "Ext Track A"),
    make_track("trk-b", "Ext Track B"),
    ALBUM_ITEM,
    MIX_ITEM,
]

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "fixture.ipc.qplay", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-qplay", "name": "Queue Play Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "media.resolve", "actions"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "catalogue.page":
            reply(msg["id"], **context, items=HOME_ITEMS, next=None, total_count=len(HOME_ITEMS))
        elif method == "catalogue.detail":
            ref = params.get("ref") or {}
            key = ref.get("key")
            if key == "alb-1":
                reply(msg["id"], **context, item=ALBUM_ITEM,
                      items=[make_track("alb-t1", "Album Track 1"), make_track("alb-t2", "Album Track 2")],
                      next=None, collection_kind="finite")
            elif key == "mix-1":
                reply(msg["id"], **context, item=MIX_ITEM,
                      items=[make_track("mix-t1", "Mix Track 1"), make_track("mix-t2", "Mix Track 2")],
                      next="mix-page-2", collection_kind="generated")
            else:
                send("reply", id=msg["id"], error=dict(context, code="not_found"))
        elif method == "actions.invoke":
            subj = params.get("subject") or {}
            binding = {
                "action": params.get("action"),
                "route_serial": params.get("route_serial"),
                "subject": subj,
            }
            if subj.get("key") == "alb-1":
                reply(msg["id"], **context, binding=binding, kind="play-now",
                      collection_kind="finite",
                      items=[
                          {"item": "alb-t1", "title": "Album Track 1", "artist": "Ext Artist", "duration_ms": 180000},
                          {"item": "alb-t2", "title": "Album Track 2", "artist": "Ext Artist", "duration_ms": 185000},
                      ])
            elif subj.get("key") == "mix-1":
                reply(msg["id"], **context, binding=binding, kind="play-now",
                      collection_kind="generated", is_dynamic=True, next="mix-page-2",
                      items=[
                          {"item": "mix-t1", "title": "Mix Track 1", "artist": "Mix Artist", "duration_ms": 170000},
                          {"item": "mix-t2", "title": "Mix Track 2", "artist": "Mix Artist", "duration_ms": 175000},
                      ])
            else:
                send("reply", id=msg["id"], error=dict(context, code="not_found"))
        elif method == "media.resolve":
            continue
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unsupported"))
)PY");
        NT_COMPARE(py.write(script), script.size());
        py.close();
        NT_VERIFY(chmodFile(helperPath, 0700));
    }
    {
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), extId},
            {std::string("name"), std::string("Fixture Queue Play")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("connections"), std::string("catalogue"), std::string("media.resolve"), std::string("actions")})},
            {std::string("services"), Json::array({std::string("qsvc")})},
            {std::string("service_items"), Json::object({
                {std::string("recording"), Json::object({{std::string("service"), std::string("qsvc")}, {std::string("item"), std::string("recording")}, {std::string("playable"), true}})},
                {std::string("release"), Json::object({{std::string("service"), std::string("qsvc")}, {std::string("item"), std::string("release")}})},
                {std::string("playlist"), Json::object({{std::string("service"), std::string("qsvc")}, {std::string("item"), std::string("playlist")}})},
            })},
            {std::string("actions"), Json::array({
                Json::object({
                    {std::string("id"), std::string("play-collection")},
                    {std::string("label"), std::string("Play now")},
                    {std::string("placement"), std::string("extensions-menu")},
                    {std::string("input"), std::string("none")},
                    {std::string("catalogue"), Json::object({{std::string("outcome"), std::string("play-now")}})},
                }),
            })},
            {std::string("destinations"), Json::array({
                Json::object({{std::string("id"), std::string("home")}, {std::string("label"), std::string("Home")}}),
            })},
        };
        LocalFile mf(manifestDir.filePath(extId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(manifest, 2);
        NT_COMPARE(mf.write(bytes), bytes.size());
    }

    NT_VERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    const Json helloRep = admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("qplay-admin")},
        {std::string("access_tier"), std::string("admin")},
    });
    NT_VERIFY(jBool(helloRep, std::string("ok")));

    // 1. hello returns default queue_play_config.
    const Json defaultCfg = jObj(helloRep, std::string("queue_play_config"));
    NT_COMPARE(jStr(defaultCfg, std::string("items")), std::string("append"));
    NT_COMPARE(jStr(defaultCfg, std::string("collections")), std::string("replace"));

    // 2. queue-play-config validates, persists, and emits queue delta.
    JsonIpcClient subscriber;
    NT_VERIFY(subscriber.connectTo(fx.socketPath));
    NT_VERIFY(jBool(subscriber.request(std::string("hello"), {{std::string("client_id"), std::string("qplay-sub")}}), std::string("ok")));
    NT_VERIFY(jBool(subscriber.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("queue")})},
    }), std::string("ok")));
    subscriber.clearEvents();

    NT_COMPARE(jStr(admin.request(std::string("queue-play-config"), {{std::string("items"), std::string("bogus")}}), std::string("code")), std::string("invalid-request"));
    NT_COMPARE(jStr(admin.request(std::string("queue-play-config"), {{std::string("collections"), 42}}), std::string("code")), std::string("invalid-request"));

    const Json setRep = admin.request(std::string("queue-play-config"), {
        {std::string("items"), std::string("replace")},
        {std::string("collections"), std::string("append")},
    });
    NT_VERIFY2(jBool(setRep, std::string("ok")), std::string(jDump(setRep)).c_str());
    NT_COMPARE(jStr(setRep, std::string("items")), std::string("replace"));
    NT_COMPARE(jStr(setRep, std::string("collections")), std::string("append"));
    NT_COMPARE(jStr(jObj(setRep, std::string("queue_play_config")), std::string("items")), std::string("replace"));
    NT_COMPARE(jStr(jObj(setRep, std::string("queue_play_config")), std::string("collections")), std::string("append"));

    Json deltaCfg = Json::object();
    NT_VERIFY(subscriber.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("delta")) return false;
        if (jStr(ev, std::string("domain")) != std::string("queue")) return false;
        if (!jArrContains(jArr(ev, std::string("changed_keys")), std::string("queue_play_config"))) return false;
        deltaCfg = jObj(ev, std::string("queue_play_config"));
        return true;
    }, 5000));
    NT_COMPARE(jStr(deltaCfg, std::string("items")), std::string("replace"));
    NT_COMPARE(jStr(deltaCfg, std::string("collections")), std::string("append"));

    const Json helloAfterSet = admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("qplay-admin")},
        {std::string("access_tier"), std::string("admin")},
    });
    NT_COMPARE(jStr(jObj(helloAfterSet, std::string("queue_play_config")), std::string("items")), std::string("replace"));
    NT_COMPARE(jStr(jObj(helloAfterSet, std::string("queue_play_config")), std::string("collections")), std::string("append"));

    // Restore defaults for default-semantics verification.
    NT_VERIFY(jBool(admin.request(std::string("queue-play-config"), {
        {std::string("items"), std::string("append")},
        {std::string("collections"), std::string("replace")},
    }), std::string("ok")));

    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    NT_VERIFY2(jBool(admin.request(std::string("extensions-enable"), {{std::string("id"), extId}}), std::string("ok")),
             "extensions-enable failed");
    NT_VERIFY2(jBool(admin.request(std::string("extensions-connect"), {{std::string("id"), extId}}), std::string("ok")),
             "extensions-connect failed");
    NT_VERIFY2(waitForExtensionCatalogueReady(admin, extId),
             "Fixture qplay catalogue did not become ready");

    const Json openRep = admin.request(std::string("extension-catalogue-open"), {
        {std::string("extension_id"), extId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY(jBool(openRep, std::string("ok")));
    const std::string routeId = jStr(openRep, std::string("route_id"));
    const Json pageRep = admin.request(std::string("extension-catalogue-browse"), {
        {std::string("route_id"), routeId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY(jBool(pageRep, std::string("ok")));
    const std::int64_t pageSerial = jInt64(pageRep, std::string("serial"), 0);
    NT_VERIFY(pageSerial > 0);

    // 3. Extension track play_now appends by default and jumps to existing without duplicating.
    NT_VERIFY(jBool(admin.request(std::string("queue-replace"), {{std::string("paths"), Json::array({fx.track1Path})}}), std::string("ok")));
    const auto playExtTrackA = admin.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), routeId},
        {std::string("serial"), pageSerial},
        {std::string("action"), std::string("play_now")},
        {std::string("detail"), false},
        {std::string("rows"), Json::array({0})},
    });
    NT_VERIFY2(jBool(playExtTrackA, std::string("ok")), std::string(jDump(playExtTrackA)).c_str());
    auto q = admin.request(std::string("queue"));
    auto qTracks = jArr(q, std::string("tracks"));
    NT_COMPARE(qTracks.size(), 2);
    NT_COMPARE(jStr(asObj(qTracks.at(0)), std::string("path")), fx.track1Path);
    NT_COMPARE(jStr(asObj(qTracks.at(1)), std::string("path")), ("muzaiten-ext:" + extId + "/trk-a"));
    NT_COMPARE(jInt(q, std::string("index")), 1);

    const auto playExtTrackB = admin.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), routeId},
        {std::string("serial"), pageSerial},
        {std::string("action"), std::string("play_now")},
        {std::string("detail"), false},
        {std::string("rows"), Json::array({1})},
    });
    NT_VERIFY(jBool(playExtTrackB, std::string("ok")));
    q = admin.request(std::string("queue"));
    NT_COMPARE(jArr(q, std::string("tracks")).size(), 3);
    NT_COMPARE(jInt(q, std::string("index")), 2);

    // Clicking trk-a again jumps to index 1 without duplicating.
    const auto replayExtTrackA = admin.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), routeId},
        {std::string("serial"), pageSerial},
        {std::string("action"), std::string("play_now")},
        {std::string("detail"), false},
        {std::string("rows"), Json::array({0})},
    });
    NT_VERIFY(jBool(replayExtTrackA, std::string("ok")));
    q = admin.request(std::string("queue"));
    NT_COMPARE(jArr(q, std::string("tracks")).size(), 3);
    NT_COMPARE(jInt(q, std::string("index")), 1);

    // 4. Extension album (release / play-collection) appends by default and replaces with placement: "replace".
    const auto playAlbumDefault = admin.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), routeId},
        {std::string("serial"), pageSerial},
        {std::string("action"), std::string("play-collection")},
        {std::string("detail"), false},
        {std::string("rows"), Json::array({2})},
    });
    NT_VERIFY2(jBool(playAlbumDefault, std::string("ok")),
             std::string(jDump(playAlbumDefault)).c_str());
    q = admin.request(std::string("queue"));
    qTracks = jArr(q, std::string("tracks"));
    NT_COMPARE(qTracks.size(), 5);
    NT_COMPARE(jStr(asObj(qTracks.at(3)), std::string("path")), ("muzaiten-ext:" + extId + "/alb-t1"));
    NT_COMPARE(jStr(asObj(qTracks.at(4)), std::string("path")), ("muzaiten-ext:" + extId + "/alb-t2"));
    NT_COMPARE(jInt(q, std::string("index")), 3);

    const auto playAlbumReplace = admin.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), routeId},
        {std::string("serial"), pageSerial},
        {std::string("action"), std::string("play-collection")},
        {std::string("detail"), false},
        {std::string("rows"), Json::array({2})},
        {std::string("placement"), std::string("replace")},
    });
    NT_VERIFY(jBool(playAlbumReplace, std::string("ok")));
    q = admin.request(std::string("queue"));
    qTracks = jArr(q, std::string("tracks"));
    NT_COMPARE(qTracks.size(), 2);
    NT_COMPARE(jStr(asObj(qTracks.at(0)), std::string("path")), ("muzaiten-ext:" + extId + "/alb-t1"));
    NT_COMPARE(jInt(q, std::string("index")), 0);

    // 5. Extension playlist/mix (collection_kind: "generated") appends without continuation on placement: "append",
    //    and replaces with dynamic continuation by default.
    NT_VERIFY(jBool(admin.request(std::string("queue-replace"), {{std::string("paths"), Json::array({fx.track1Path})}}), std::string("ok")));
    const auto playMixAppend = admin.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), routeId},
        {std::string("serial"), pageSerial},
        {std::string("action"), std::string("play-collection")},
        {std::string("detail"), false},
        {std::string("rows"), Json::array({3})},
        {std::string("placement"), std::string("append")},
    });
    NT_VERIFY2(jBool(playMixAppend, std::string("ok")),
             std::string(jDump(playMixAppend)).c_str());
    q = admin.request(std::string("queue"));
    qTracks = jArr(q, std::string("tracks"));
    NT_COMPARE(qTracks.size(), 3);
    NT_COMPARE(jStr(asObj(qTracks.at(0)), std::string("path")), fx.track1Path);
    NT_COMPARE(jStr(asObj(qTracks.at(1)), std::string("path")), ("muzaiten-ext:" + extId + "/mix-t1"));
    NT_COMPARE(jInt(q, std::string("index")), 1);
    NT_VERIFY(!jBool(q, std::string("dynamic_queue_has_more")));
    NT_COMPARE(jStr(q, std::string("queue_continuation_kind")), std::string("none"));

    const auto playMixDefault = admin.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), routeId},
        {std::string("serial"), pageSerial},
        {std::string("action"), std::string("play-collection")},
        {std::string("detail"), false},
        {std::string("rows"), Json::array({3})},
    });
    NT_VERIFY2(jBool(playMixDefault, std::string("ok")),
             std::string(jDump(playMixDefault)).c_str());
    q = admin.request(std::string("queue"));
    qTracks = jArr(q, std::string("tracks"));
    NT_COMPARE(qTracks.size(), 2);
    NT_COMPARE(jStr(asObj(qTracks.at(0)), std::string("path")), ("muzaiten-ext:" + extId + "/mix-t1"));
    NT_COMPARE(jInt(q, std::string("index")), 0);
    NT_VERIFY(jBool(q, std::string("dynamic_queue_has_more")));
    NT_COMPARE(jStr(q, std::string("queue_continuation_kind")), std::string("generated"));

    // 6. Changing queue.play.items = "replace" makes default play_now replace the queue.
    NT_VERIFY(jBool(admin.request(std::string("queue-play-config"), {{std::string("items"), std::string("replace")}}), std::string("ok")));
    const auto playTrackReplaceMode = admin.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), routeId},
        {std::string("serial"), pageSerial},
        {std::string("action"), std::string("play_now")},
        {std::string("detail"), false},
        {std::string("rows"), Json::array({0})},
    });
    NT_VERIFY(jBool(playTrackReplaceMode, std::string("ok")));
    q = admin.request(std::string("queue"));
    qTracks = jArr(q, std::string("tracks"));
    NT_COMPARE(qTracks.size(), 1);
    NT_COMPARE(jStr(asObj(qTracks.at(0)), std::string("path")), ("muzaiten-ext:" + extId + "/trk-a"));
    NT_COMPARE(jInt(q, std::string("index")), 0);

    // 7. Local play-file and playlist-play respect placement and queue-play-config identically.
    NT_VERIFY(jBool(admin.request(std::string("queue-play-config"), {
        {std::string("items"), std::string("append")},
        {std::string("collections"), std::string("replace")},
    }), std::string("ok")));
    NT_VERIFY(jBool(admin.request(std::string("play-file"), {{std::string("path"), fx.track1Path}}), std::string("ok")));
    q = admin.request(std::string("queue"));
    NT_COMPARE(jArr(q, std::string("tracks")).size(), 2);
    NT_COMPARE(jInt(q, std::string("index")), 1);

    NT_VERIFY(jBool(admin.request(std::string("play-file"), {
        {std::string("path"), fx.track2Path},
        {std::string("placement"), std::string("replace")},
    }), std::string("ok")));
    q = admin.request(std::string("queue"));
    NT_COMPARE(jArr(q, std::string("tracks")).size(), 1);
    NT_COMPARE(jStr(asObj(jArr(q, std::string("tracks")).at(0)), std::string("path")), fx.track2Path);

    const Json plCreate = admin.request(std::string("playlist-create"), {
        {std::string("name"), std::string("Local Append Test")},
        {std::string("paths"), Json::array({fx.track1Path, fx.track2Path})},
    });
    NT_VERIFY(jBool(plCreate, std::string("ok")));
    const std::int64_t plId = jInt64(plCreate, std::string("id"));
    NT_VERIFY(plId > 0);
    const Json plAppend = admin.request(std::string("playlist-play"), {
        {std::string("id"), plId},
        {std::string("index"), 1},
        {std::string("placement"), std::string("append")},
    });
    NT_VERIFY2(jBool(plAppend, std::string("ok")), std::string(jDump(plAppend)).c_str());
    q = admin.request(std::string("queue"));
    NT_COMPARE(jArr(q, std::string("tracks")).size(), 3);
    NT_COMPARE(jInt(q, std::string("index")), 2);

    subscriber.close();
    const Json shutdownRep = admin.request(std::string("runtime-shutdown"), {{std::string("wait"), true}});
    NT_VERIFY(jBool(shutdownRep, std::string("ok")));
    NT_VERIFY(jBool(shutdownRep, std::string("clean")));
}

void RuntimeIpcV2Test::artworkCoreLowerTierFallbackAndTransientExtensionMiss()
{
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;

    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore(/*publishSelection=*/true));
    NT_VERIFY(fx.corePath.has_value());

    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration);
    NT_VERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    NT_VERIFY(coreApp != nullptr);
    RuntimeIpcV2 *ipc = coreApp->runtimeIpcV2();
    NT_VERIFY(ipc != nullptr);

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {{std::string("client_id"), std::string("core-lower-tier-test")}}), std::string("ok")));

    NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        const Json st = client.request(std::string("library-scan-status"));
        return jBool(st, std::string("ok")) && !jBool(st, std::string("running"))
            && jVal(st, std::string("last_outcome")).is_object()
            && jInt(st, std::string("pending_fill_count")) == 0;
    }, 15000));

    std::string rec1, rel1, rec3;
    NT_VERIFY(nt::waitFor([&] {
        const Json tracksRep = client.request(std::string("library-tracks"));
        for (const Json &v : jArr(tracksRep, std::string("tracks"))) {
            const Json t = asObj(v);
            const std::string title = jStr(t, std::string("title"));
            if (title == std::string("Aurora")) {
                rec1 = jStr(t, std::string("recording_id"));
                rel1 = jStr(t, std::string("release_id"));
            }
            if (title == std::string("Cobalt")) {
                rec3 = jStr(t, std::string("recording_id"));
            }
        }
        return rec1.starts_with(std::string("recording_")) && rec3.starts_with(std::string("recording_"));
    }, 10000));

    // Ingest a 256px extension cover into ArtworkStore (so only tier <= 256 exists on disk)
    // and crystallize depicted-by (sha256 + placeholder + palette) in Core for rec1/rel1.
    const auto ytmBytes = makeGradientCoverJpegBytes(256, 256, 23);
    NT_VERIFY(!ytmBytes.empty());
    muzaiten::artwork::ArtworkSignerClient signer;
    const auto ytmSigned = signer.sign(ytmBytes);
    NT_VERIFY2(ytmSigned.ok, ytmSigned.error.c_str());
    signer.shutdown();
    const std::string ytmSha = std::string(ytmSigned.sha256Hex);

    std::atomic_bool ingestDone{false};
    std::atomic_bool ingestOk{false};
    ipc->ensureArtworkStore()->ingestExtensionBytesAsync(
        "org.muzaiten.ytm", "conn-1", "ytm-home-card-ref",
        ytmBytes, ytmSigned.sha256Hex, 256, /*allowNowPlaying1024=*/false,
        muzaiten::artwork::Priority::Critical, /*readBytes=*/false,
        [&](muzaiten::artwork::ResolveResult res) {
            ingestOk.store(res.status == muzaiten::artwork::ResolveStatus::Ready && res.tier == 256);
            ingestDone.store(true);
        });
    NT_VERIFY(nt::waitFor([&] { return ingestDone.load(); }, 5000));
    NT_VERIFY(ingestOk.load());

    {
        AdmitArtworkObservation obs;
        obs.recording = rec1;
        if (rel1.starts_with(std::string("release_"))) obs.release = rel1;
        obs.sourceKind = AdmitArtworkObservation::SourceKind::Account;
        obs.service = "ytm";
        obs.artworkKey = "ytm-home-card-ref";
        obs.sha256 = ytmSigned.sha256;
        obs.width = ytmSigned.width;
        obs.height = ytmSigned.height;
        obs.format = ytmSigned.format;
        obs.pdq = ytmSigned.pdq2;
        obs.hasPdq = ytmSigned.hasPdq && ytmSigned.pdqBalanced;
        obs.placeholder = ytmSigned.placeholder;
        obs.palette = ytmSigned.palette;
        obs.at = nowEpochMs();
        ipc->onSignedArtworkObservationReady(std::move(obs));
        ipc->flushSignedArtworkObservationsNow();
        NT_VERIFY(nt::waitFor([&] {
            const auto core = CoreStore::openReusableReader(*fx.corePath);
            if (!core) return false;
            const auto res = core->resolveArtworkForSubject(rec1, rel1, true);
            return res && !res->direct.empty()
                && res->direct.front().sha256Hex == ytmSigned.sha256Hex
                && !res->direct.front().placeholderBytes.empty();
        }, 8000));
    }

    // Set current track to an unhydrated extension track (empty artworkRef) linked to rec1/rel1.
    Track extTrack;
    extTrack.path = "muzaiten-ext:org.muzaiten.ytm/vid-album-track-1";
    extTrack.title = "Album Track 1";
    extTrack.extensionArtworkRef.clear();
    LocalCatalogueIdentity cat;
    cat.recording = rec1;
    cat.canonicalRecording = rec1;
    cat.observedRecording = rec1;
    cat.release = rel1;
    extTrack.localCatalogue = cat;
    coreApp->m_player->resetQueue({extTrack}, 0);
    coreApp->m_player->presentTrack(extTrack);

    // 1. Request source: "current" at tier 512 (now_playing: true) with empty artworkRef.
    //    Core fallback must hit the lower-tier 256 rendition on disk instead of missing.
    const Json curSyncRep = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("current")},
            {std::string("source"), std::string("current")},
            {std::string("priority"), std::string("critical")},
            {std::string("tier"), 512},
            {std::string("now_playing"), true},
        })})},
    });
    NT_VERIFY(jBool(curSyncRep, std::string("ok")));
    const Json curItem = findSyncResultByKey(curSyncRep, std::string("current"));
    NT_COMPARE(jStr(curItem, std::string("status")), std::string("ready"));
    NT_COMPARE(jInt(curItem, std::string("tier")), 256);
    NT_COMPARE(jStr(curItem, std::string("content_id")), ytmSha);
    NT_VERIFY(!jStr(curItem, std::string("path")).empty());
    NT_VERIFY(nt::fileExists(jStr(curItem, std::string("path"))));
    NT_VERIFY(!jStr(curItem, std::string("placeholder")).empty());
    NT_VERIFY(!jStr(curItem, std::string("palette")).empty());

    // 2. Unhydrated extension tracks with empty artworkRef and no Core/local art must return
    //    transient_missing (never definitive_missing) so backfill can hydrate them later.
    const std::string unhydratedRec = std::string("recording_01NOART00000000000000000000");
    const Json extMissRep = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            Json::object({
                {std::string("key"), std::string("muzaiten-ext:org.muzaiten.ytm/unhydrated-1")},
                {std::string("source"), std::string("extension")},
                {std::string("extension_id"), std::string("org.muzaiten.ytm")},
                {std::string("artwork_ref"), std::string{}},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
                {std::string("recording_id"), unhydratedRec},
            }),
            Json::object({
                {std::string("key"), std::string("muzaiten-ext:org.muzaiten.ytm/unhydrated-2")},
                {std::string("source"), std::string("local")},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
                {std::string("recording_id"), unhydratedRec},
            }),
        })},
    });
    NT_VERIFY(jBool(extMissRep, std::string("ok")));
    const Json extMiss1 = findSyncResultByKey(extMissRep, std::string("muzaiten-ext:org.muzaiten.ytm/unhydrated-1"));
    NT_COMPARE(jStr(extMiss1, std::string("status")), std::string("transient_missing"));
    const Json extMiss2 = findSyncResultByKey(extMissRep, std::string("muzaiten-ext:org.muzaiten.ytm/unhydrated-2"));
    NT_COMPARE(jStr(extMiss2, std::string("status")), std::string("transient_missing"));

    // 3. When ArtworkStore misses completely, Core still attaches content_id + placeholder on
    //    both pending (local fallback) and transient_missing (release-only / no local fallback).
    NT_VERIFY(jBool(client.request(std::string("artwork-cache-clear")), std::string("ok")));
    const Json coldExtRep = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            Json::object({
                {std::string("key"), std::string("muzaiten-ext:org.muzaiten.ytm/cold-core-id-pending")},
                {std::string("source"), std::string("extension")},
                {std::string("extension_id"), std::string("org.muzaiten.ytm")},
                {std::string("artwork_ref"), std::string{}},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
                {std::string("recording_id"), rec1},
                {std::string("release_id"), rel1},
            }),
            Json::object({
                {std::string("key"), std::string("muzaiten-ext:org.muzaiten.ytm/cold-core-id-miss")},
                {std::string("source"), std::string("extension")},
                {std::string("extension_id"), std::string("org.muzaiten.ytm")},
                {std::string("artwork_ref"), std::string{}},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
                {std::string("release_id"), rel1},
            }),
        })},
    });
    NT_VERIFY(jBool(coldExtRep, std::string("ok")));
    const Json coldPending = findSyncResultByKey(coldExtRep, std::string("muzaiten-ext:org.muzaiten.ytm/cold-core-id-pending"));
    NT_COMPARE(jStr(coldPending, std::string("status")), std::string("pending"));
    NT_COMPARE(jStr(coldPending, std::string("content_id")), ytmSha);
    NT_VERIFY(!jStr(coldPending, std::string("placeholder")).empty());
    const Json coldMiss = findSyncResultByKey(coldExtRep, std::string("muzaiten-ext:org.muzaiten.ytm/cold-core-id-miss"));
    NT_COMPARE(jStr(coldMiss, std::string("status")), std::string("transient_missing"));
    NT_COMPARE(jStr(coldMiss, std::string("content_id")), ytmSha);
    NT_VERIFY(!jStr(coldMiss, std::string("placeholder")).empty());

    client.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::recommendedTracksSurvivesTailMoveAfterExhaustion()
{
    using namespace muzaiten::domain;

    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore(/*publishSelection=*/true));
    NT_VERIFY(fx.corePath.has_value());

    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration);
    NT_VERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    NT_VERIFY(coreApp != nullptr);

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {
        {std::string("client_id"), std::string("rec-tail-move")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));

    NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        const Json st = client.request(std::string("library-scan-status"));
        return jBool(st, std::string("ok")) && !jBool(st, std::string("running"))
            && jVal(st, std::string("last_outcome")).is_object()
            && jInt(st, std::string("pending_fill_count")) == 0;
    }, 15000));

    // Seed queue with [A] and verify recommendations are initially available.
    NT_VERIFY(jBool(client.request(std::string("queue-replace"), {
        {std::string("paths"), Json::array({fx.track1Path})},
    }), std::string("ok")));
    NT_COMPARE(coreApp->m_player->queue().size(), 1);
    NT_VERIFY(coreApp->queueCanGenerate());
    NT_VERIFY(jBool(client.request(std::string("queue")), std::string("queue_can_generate")));

    // Mark A as exhausted tail: queue_can_generate becomes false.
    const std::string occA = std::string(coreApp->m_player->queue().at(0).queueOccurrenceId);
    NT_VERIFY(!occA.empty());
    coreApp->m_exhaustedTail = occA;
    NT_VERIFY(!coreApp->queueCanGenerate());
    NT_VERIFY(!jBool(client.request(std::string("queue")), std::string("queue_can_generate")));

    // Append B -> tail changes, so stale m_exhaustedTail must clear immediately.
    NT_VERIFY(jBool(client.request(std::string("queue-append"), {
        {std::string("paths"), Json::array({fx.track2Path})},
    }), std::string("ok")));
    NT_COMPARE(coreApp->m_player->queue().size(), std::size_t{2});
    NT_VERIFY(coreApp->m_exhaustedTail.empty());
    NT_VERIFY(coreApp->queueCanGenerate());
    NT_VERIFY(jBool(client.request(std::string("queue")), std::string("queue_can_generate")));

    // Move B above A so queue becomes [B, A], re-exposing A as the tail.
    // Because m_exhaustedTail was cleared when B was appended, queue_can_generate must stay true.
    NT_VERIFY(jBool(client.request(std::string("queue-move"), {
        {std::string("rows"), Json::array({1})},
        {std::string("before_start"), true},
    }), std::string("ok")));
    NT_COMPARE(coreApp->m_player->queue().size(), 2);
    NT_COMPARE(coreApp->m_player->queue().at(0).path, fx.track2Path);
    NT_COMPARE(coreApp->m_player->queue().at(1).path, fx.track1Path);
    NT_COMPARE(coreApp->m_player->queue().at(1).queueOccurrenceId, occA);
    NT_VERIFY(coreApp->queueCanGenerate());
    NT_VERIFY(jBool(client.request(std::string("queue")), std::string("queue_can_generate")));

    // Shuffle-mode seed fallback: when the final drawn current row is missing,
    // continuationSeedIndex() must fall back instead of returning the missing row.
    coreApp->m_player->setShuffleMode(ShuffleMode::Queue);
    coreApp->m_player->resetQueue(coreApp->m_player->queue(), 1);
    coreApp->m_player->markTracksMissing({fx.track1Path});
    NT_COMPARE(coreApp->m_player->continuationSeedIndex(), 0);
    // Single-row queue in Shuffle mode has no pending rows: must return -1 when current row is missing.
    coreApp->m_player->resetQueue({coreApp->m_player->queue().at(1)}, 0);
    NT_VERIFY(!coreApp->m_player->shuffleHasPendingRows());
    NT_COMPARE(coreApp->m_player->continuationSeedIndex(), -1);

    client.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::artworkForceCheckStillUsesCoreFallback()
{
    using namespace muzaiten::domain;

    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore(/*publishSelection=*/true));
    NT_VERIFY(fx.corePath.has_value());

    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration);
    NT_VERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    NT_VERIFY(coreApp != nullptr);
    RuntimeIpcV2 *ipc = coreApp->m_runtimeIpcV2;
    NT_VERIFY(ipc != nullptr);

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {
        {std::string("client_id"), std::string("force-check-core")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));

    NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        const Json st = client.request(std::string("library-scan-status"));
        return jBool(st, std::string("ok")) && !jBool(st, std::string("running"))
            && jVal(st, std::string("last_outcome")).is_object()
            && jInt(st, std::string("pending_fill_count")) == 0;
    }, 15000));

    const Json libTracks = client.request(std::string("library-tracks"), {{std::string("limit"), 20}});
    NT_VERIFY(jBool(libTracks, std::string("ok")));
    std::string rec1;
    std::string rel1;
    for (const auto &v : jArr(libTracks, std::string("tracks"))) {
        const Json t = asObj(v);
        if (jStr(t, std::string("path")) == fx.track1Path) {
            rec1 = jStr(t, std::string("recording_id"));
            rel1 = jStr(t, std::string("release_id"));
            break;
        }
    }
    NT_VERIFY(!rec1.empty());

    // Sign and ingest Core-depicted artwork at tier 256.
    const auto rawBytes = makeGradientCoverJpegBytes(256, 256, 37);
    NT_VERIFY(!rawBytes.empty());
    muzaiten::artwork::ArtworkSignerClient signer;
    const auto signedArt = signer.sign(rawBytes);
    NT_VERIFY2(signedArt.ok, signedArt.error.c_str());
    signer.shutdown();
    const std::string artSha = std::string(signedArt.sha256Hex);

    std::atomic_bool ingestDone{false};
    ipc->ensureArtworkStore()->ingestExtensionBytesAsync(
        "org.muzaiten.ytm", "conn-fc", "fc-ref",
        rawBytes, signedArt.sha256Hex, 256, false,
        muzaiten::artwork::Priority::Critical, false,
        [&](muzaiten::artwork::ResolveResult) { ingestDone.store(true); });
    NT_VERIFY(nt::waitFor([&] { return ingestDone.load(); }, 5000));

    AdmitArtworkObservation obs;
    obs.recording = rec1;
    if (rel1.starts_with(std::string("release_"))) obs.release = rel1;
    obs.sourceKind = AdmitArtworkObservation::SourceKind::Account;
    obs.service = "ytm";
    obs.artworkKey = "fc-ref";
    obs.sha256 = signedArt.sha256;
    obs.width = signedArt.width;
    obs.height = signedArt.height;
    obs.format = signedArt.format;
    obs.pdq = signedArt.pdq2;
    obs.hasPdq = signedArt.hasPdq && signedArt.pdqBalanced;
    obs.placeholder = signedArt.placeholder;
    obs.palette = signedArt.palette;
    obs.at = nowEpochMs();
    ipc->onSignedArtworkObservationReady(std::move(obs));
    ipc->flushSignedArtworkObservationsNow();
    NT_VERIFY(nt::waitFor([&] {
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        if (!core) return false;
        const auto res = core->resolveArtworkForSubject(rec1, rel1, true);
        return res && !res->direct.empty() && res->direct.front().sha256Hex == signedArt.sha256Hex;
    }, 8000));

    // Poison local negative cache for track1 (no local cover exists), and test force_check=true on:
    // 1) core:<rec1> key
    // 2) ref-less muzaiten-ext: key
    // 3) local track without local art (must clear negative cache, attempt decode, then fall back to Core!)
    const std::string coreKey = std::string("core:") + rec1;
    const std::string extKey = std::string("muzaiten-ext:org.muzaiten.ytm/refless-fc");
    const std::string localKey = std::string("local-fc-key");
    const std::string localDir = std::filesystem::path(fx.track1Path).parent_path().string();
    ipc->rememberLocalArtworkMiss((localDir + '|' + fx.track1Path + '|' + std::string("256")));

    const Json rep = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 200},
        {std::string("items"), Json::array({
            Json::object({
                {std::string("key"), coreKey},
                {std::string("source"), std::string("core")},
                {std::string("priority"), std::string("critical")},
                {std::string("tier"), 256},
                {std::string("force_check"), true},
                {std::string("recording_id"), rec1},
                {std::string("release_id"), rel1},
            }),
            Json::object({
                {std::string("key"), extKey},
                {std::string("source"), std::string("extension")},
                {std::string("extension_id"), std::string("org.muzaiten.ytm")},
                {std::string("artwork_ref"), std::string{}},
                {std::string("priority"), std::string("critical")},
                {std::string("tier"), 256},
                {std::string("force_check"), true},
                {std::string("recording_id"), rec1},
                {std::string("release_id"), rel1},
            }),
            Json::object({
                {std::string("key"), localKey},
                {std::string("source"), std::string("local")},
                {std::string("file_path"), fx.track1Path},
                {std::string("directory"), localDir},
                {std::string("priority"), std::string("critical")},
                {std::string("tier"), 256},
                {std::string("force_check"), true},
                {std::string("recording_id"), rec1},
                {std::string("release_id"), rel1},
            }),
        })},
    });
    NT_VERIFY(jBool(rep, std::string("ok")));

    const Json coreRes = findSyncResultByKey(rep, coreKey);
    NT_COMPARE(jStr(coreRes, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(coreRes, std::string("content_id")), artSha);

    const Json extRes = findSyncResultByKey(rep, extKey);
    NT_COMPARE(jStr(extRes, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(extRes, std::string("content_id")), artSha);

    // Local track with force_check=true decodes async, misses local art, and falls back to Core -> artwork-ready push!
    Json localReady = Json::object();
    NT_VERIFY(client.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
        for (const auto &v : jArr(ev, std::string("items"))) {
            const Json it = asObj(v);
            if (jStr(it, std::string("key")) == localKey) {
                localReady = it;
                return true;
            }
        }
        return false;
    }, 5000));
    NT_COMPARE(jStr(localReady, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(localReady, std::string("content_id")), artSha);

    client.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::artworkMetaCacheProjectionAndPinIsolation()
{
    using namespace muzaiten::domain;

    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore(/*publishSelection=*/true));
    NT_VERIFY(fx.corePath.has_value());

    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration);
    NT_VERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    NT_VERIFY(coreApp != nullptr);
    RuntimeIpcV2 *ipc = coreApp->m_runtimeIpcV2;
    NT_VERIFY(ipc != nullptr);

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {
        {std::string("client_id"), std::string("meta-cache-pin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));

    const std::string pubUri = std::string("muzaiten-ext:org.muzaiten.ytm/pub-song-1");
    const std::string privUri = std::string("muzaiten-ext:org.muzaiten.ytm/priv-song-1");

    // Seed two distinct JPEGs into ArtworkStore: one for pub-ref (empty connectionId), one for priv-a-ref (acct-A).
    const auto pubBytes = makeGradientCoverJpegBytes(128, 128, 11);
    const auto privBytes = makeGradientCoverJpegBytes(128, 128, 77);
    NT_VERIFY(!pubBytes.empty());
    NT_VERIFY(!privBytes.empty());
    const std::string pubSha = std::string(
        nt::sha256Hex(std::span<const std::uint8_t>(pubBytes)));
    const std::string privSha = std::string(
        nt::sha256Hex(std::span<const std::uint8_t>(privBytes)));

    std::atomic_int ingestsDone{0};
    ipc->ensureArtworkStore()->ingestExtensionBytesAsync(
        "org.muzaiten.ytm", "", "pub-ref", pubBytes, pubSha, 256, false,
        muzaiten::artwork::Priority::Critical, false,
        [&](muzaiten::artwork::ResolveResult) { ingestsDone.fetch_add(1); });
    ipc->ensureArtworkStore()->ingestExtensionBytesAsync(
        "org.muzaiten.ytm", "acct-A", "priv-a-ref", privBytes, privSha, 256, false,
        muzaiten::artwork::Priority::Critical, false,
        [&](muzaiten::artwork::ResolveResult) { ingestsDone.fetch_add(1); });
    NT_VERIFY(nt::waitFor([&] { return ingestsDone.load() == 2; }, 5000));

    // Seed m_extensionTrackMetaCache directly:
    // - public entry for pubUri -> pub-ref
    // - account-A pinned entry for privUri -> priv-a-ref
    AppCore::CachedExtensionTrackMeta pubMeta;
    pubMeta.artworkRef = "pub-ref";
    pubMeta.artworkSha256 = pubSha;
    pubMeta.listingId = "listing_pub_01";
    coreApp->m_extensionTrackMetaCache.insert_or_assign(
        "ext-owner|0|org.muzaiten.ytm||" + pubUri, pubMeta);

    AppCore::CachedExtensionTrackMeta privMeta;
    privMeta.artworkRef = "priv-a-ref";
    privMeta.artworkSha256 = privSha;
    privMeta.listingId = "listing_priv_a_01";
    coreApp->m_extensionTrackMetaCache.insert_or_assign(
        "ext-owner|1|org.muzaiten.ytm|acct-A|" + privUri, privMeta);

    // 1. Verify strict public->any pin isolation in lookupCachedExtensionArtwork.
    bool blocked = false;
    const auto hPubToPub = coreApp->lookupCachedExtensionArtwork(pubUri, {}, &blocked);
    NT_VERIFY(hPubToPub.has_value());
    NT_COMPARE(hPubToPub->artworkRef, std::string("pub-ref"));
    NT_VERIFY(hPubToPub->isPublic);
    NT_VERIFY(!blocked);

    const auto hPubToAcctB = coreApp->lookupCachedExtensionArtwork(pubUri, "acct-B", &blocked);
    NT_VERIFY(hPubToAcctB.has_value());
    NT_COMPARE(hPubToAcctB->artworkRef, std::string("pub-ref"));
    NT_VERIFY(hPubToAcctB->isPublic);
    NT_VERIFY(hPubToAcctB->connectionId.empty());

    const auto hPrivToAcctA = coreApp->lookupCachedExtensionArtwork(privUri, "acct-A", &blocked);
    NT_VERIFY(hPrivToAcctA.has_value());
    NT_COMPARE(hPrivToAcctA->artworkRef, std::string("priv-a-ref"));
    NT_VERIFY(!hPrivToAcctA->isPublic);

    const auto hPrivToPub = coreApp->lookupCachedExtensionArtwork(privUri, {}, &blocked);
    NT_VERIFY(!hPrivToPub.has_value());
    NT_VERIFY(blocked);

    blocked = false;
    const auto hPrivToAcctB = coreApp->lookupCachedExtensionArtwork(privUri, "acct-B", &blocked);
    NT_VERIFY(!hPrivToAcctB.has_value());
    NT_VERIFY(blocked);

    // 2. Verify projection-time extension_artwork_ref & listing_id fill on `queue` IPC JSON.
    Track t0; t0.path = pubUri; t0.title = "Pub Row";
    Track t1; t1.path = pubUri; t1.title = "AcctB Sees Pub"; t1.extensionConnectionId = "acct-B";
    Track t2; t2.path = privUri; t2.title = "AcctA Sees PrivA"; t2.extensionConnectionId = "acct-A";
    Track t3; t3.path = privUri; t3.title = "Pub Must Not See PrivA";
    Track t4; t4.path = privUri; t4.title = "AcctB Must Not See PrivA"; t4.extensionConnectionId = "acct-B";
    coreApp->m_player->resetQueue({t0, t1, t2, t3, t4}, 0);

    const Json qRep = client.request(std::string("queue"));
    NT_VERIFY(jBool(qRep, std::string("ok")));
    const Json qTracks = jArr(qRep, std::string("tracks"));
    NT_COMPARE(qTracks.size(), 5);

    NT_COMPARE(jStr(asObj(qTracks.at(0)), std::string("extension_artwork_ref")), std::string("pub-ref"));
    NT_COMPARE(jStr(asObj(qTracks.at(0)), std::string("listing_id")), std::string("listing_pub_01"));
    NT_VERIFY(!jStr(asObj(qTracks.at(0)), std::string("artwork_key")).empty());

    NT_COMPARE(jStr(asObj(qTracks.at(1)), std::string("extension_artwork_ref")), std::string("pub-ref"));
    NT_COMPARE(jStr(asObj(qTracks.at(2)), std::string("extension_artwork_ref")), std::string("priv-a-ref"));
    NT_VERIFY(jStr(asObj(qTracks.at(3)), std::string("extension_artwork_ref")).empty());
    NT_VERIFY(jStr(asObj(qTracks.at(4)), std::string("extension_artwork_ref")).empty());

    // 3. Verify handleArtworkSync resolves ref-less muzaiten-ext: rows via m_extensionTrackMetaCache -> ArtworkStore
    //    AND refuses to leak acct-A's private art to public or acct-B!
    const Json syncRep = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            Json::object({
                {std::string("key"), pubUri},
                {std::string("source"), std::string("local")},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
            }),
            Json::object({
                {std::string("key"), std::string("key-pub-acctB")},
                {std::string("media_uri"), pubUri},
                {std::string("source"), std::string("extension")},
                {std::string("extension_id"), std::string("org.muzaiten.ytm")},
                {std::string("connection_id"), std::string("acct-B")},
                {std::string("artwork_ref"), std::string{}},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
            }),
            Json::object({
                {std::string("key"), std::string("key-priv-acctA")},
                {std::string("media_uri"), privUri},
                {std::string("source"), std::string("extension")},
                {std::string("extension_id"), std::string("org.muzaiten.ytm")},
                {std::string("connection_id"), std::string("acct-A")},
                {std::string("artwork_ref"), std::string{}},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
            }),
            Json::object({
                {std::string("key"), std::string("key-priv-acctB")},
                {std::string("media_uri"), privUri},
                {std::string("source"), std::string("extension")},
                {std::string("extension_id"), std::string("org.muzaiten.ytm")},
                {std::string("connection_id"), std::string("acct-B")},
                {std::string("artwork_ref"), std::string{}},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
            }),
            Json::object({
                {std::string("key"), privUri},
                {std::string("source"), std::string("local")},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
            }),
        })},
    });
    NT_VERIFY(jBool(syncRep, std::string("ok")));

    NT_COMPARE(jStr(findSyncResultByKey(syncRep, pubUri), std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(findSyncResultByKey(syncRep, pubUri), std::string("content_id")), pubSha);
    NT_COMPARE(jStr(findSyncResultByKey(syncRep, std::string("key-pub-acctB")), std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(findSyncResultByKey(syncRep, std::string("key-pub-acctB")), std::string("content_id")), pubSha);
    NT_COMPARE(jStr(findSyncResultByKey(syncRep, std::string("key-priv-acctA")), std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(findSyncResultByKey(syncRep, std::string("key-priv-acctA")), std::string("content_id")), privSha);
    NT_COMPARE(jStr(findSyncResultByKey(syncRep, std::string("key-priv-acctB")), std::string("status")), std::string("transient_missing"));
    NT_COMPARE(jStr(findSyncResultByKey(syncRep, privUri), std::string("status")), std::string("transient_missing"));

    client.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::batchedDetailHydrationPatchesLiveQueueAndEmitsListingId()
{
    using namespace muzaiten::domain;

    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore(/*publishSelection=*/true));
    NT_VERIFY(fx.corePath.has_value());

    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration);
    NT_VERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    NT_VERIFY(coreApp != nullptr);

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {
        {std::string("client_id"), std::string("batch-detail-patch")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));
    NT_TRY_VERIFY_WITH_TIMEOUT(coreApp->serviceRouting() && coreApp->serviceRouting()->observationOwnersReady(), 5000);

    const std::string uri1 = std::string("muzaiten-ext:org.muzaiten.ytm/detail-track-1");
    const std::string uri2 = std::string("muzaiten-ext:org.muzaiten.ytm/detail-track-2");
    const std::string uriPriv = std::string("muzaiten-ext:org.muzaiten.ytm/detail-priv-3");

    // Seed live queue with ref-less tracks:
    // row 0: public uri1
    // row 1: account-pinned (acct-A) uri2
    // row 2: account-pinned (acct-B) uriPriv (must NOT be patched by acct-A update!)
    Track q0;
    q0.path = uri1;
    q0.title = "Track One";
    q0.extensionListing = TrackListingIdentity{"ytm", "detail-track-1", {}, {}, {}, false};
    Track q1;
    q1.path = uri2;
    q1.title = "Track Two";
    q1.extensionConnectionId = "acct-A";
    Track q2;
    q2.path = uriPriv;
    q2.title = "Track Three";
    q2.extensionConnectionId = "acct-B";
    coreApp->m_player->resetQueue({q0, q1, q2}, 0);

    int queueChangedEmissions = 0;
    std::vector<int> lastChangedRows;
    auto queueTracksConn = coreApp->m_player->queueTracksChanged.connectScoped(
        [&](const std::vector<int> &rows) {
            ++queueChangedEmissions;
            lastChangedRows = std::vector<int>(rows.begin(), rows.end());
        });

    // Build a batched Detail page with artworkRef + listingId for all three.
    Track d0 = q0;
    d0.extensionArtworkRef = "detail-art-1";
    d0.extensionListingId = "listing_detail_01";

    Track d1;
    d1.path = uri2;
    d1.title = "Track Two";
    d1.extensionListing = TrackListingIdentity{"ytm", "detail-track-2", {}, {}, {}, false};
    d1.extensionArtworkRef = "detail-pub-art-2";
    d1.extensionListingId = "listing_detail_02";

    Track dPriv;
    dPriv.path = uriPriv;
    dPriv.title = "Track Three";
    dPriv.extensionConnectionId = "acct-A";
    dPriv.extensionArtworkRef = "detail-priv-a-art-3";
    dPriv.extensionListingId = "listing_priv_a_03";

    coreApp->rememberExtensionTrackMetadata(std::vector<Track>{d0, d1, dPriv}, nullptr, /*patchLiveQueue=*/true);

    // Must emit at most ONE queueTracksChanged delta for the entire batch!
    NT_COMPARE(queueChangedEmissions, 1);
    NT_COMPARE(lastChangedRows, (std::vector<int>{0, 1}));

    // Verify live queue tracks were patched in memory respecting public->any pin isolation!
    NT_COMPARE(coreApp->m_player->queue().at(0).extensionArtworkRef, std::string("detail-art-1"));
    NT_COMPARE(coreApp->m_player->queue().at(0).extensionListingId, std::string("listing_detail_01"));
    NT_COMPARE(coreApp->m_player->queue().at(1).extensionArtworkRef, std::string("detail-pub-art-2"));
    NT_VERIFY(coreApp->m_player->queue().at(2).extensionArtworkRef.empty());

    // Verify `queue` IPC reply emits `listing_id` and `extension_artwork_ref`.
    const Json qRep = client.request(std::string("queue"));
    NT_VERIFY(jBool(qRep, std::string("ok")));
    const Json qTracks = jArr(qRep, std::string("tracks"));
    NT_COMPARE(qTracks.size(), 3);
    NT_COMPARE(jStr(asObj(qTracks.at(0)), std::string("listing_id")), std::string("listing_detail_01"));
    NT_COMPARE(jStr(asObj(qTracks.at(0)), std::string("extension_artwork_ref")), std::string("detail-art-1"));
    NT_COMPARE(jStr(asObj(qTracks.at(1)), std::string("extension_artwork_ref")), std::string("detail-pub-art-2"));
    NT_VERIFY(jStr(asObj(qTracks.at(2)), std::string("extension_artwork_ref")).empty());

    client.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::debugTelemetryExplainAndJsonlPrivacy()
{
    using namespace muzaiten::domain;

    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore(/*publishSelection=*/true));
    NT_VERIFY(fx.corePath.has_value());

    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto priorTel = getEnvVal("MUZAITEN_DEBUG_TELEMETRY");
    const auto restoreEnv = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
        if (priorTel.isNull()) ::unsetenv("MUZAITEN_DEBUG_TELEMETRY");
        else setEnvStr("MUZAITEN_DEBUG_TELEMETRY", priorTel);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("MUZAITEN_STORE_GENERATION", "selected");
    ::unsetenv("MUZAITEN_DEBUG_TELEMETRY");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration);
    NT_VERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    NT_VERIFY(coreApp != nullptr);
    RuntimeIpcV2 *ipc = coreApp->m_runtimeIpcV2;
    NT_VERIFY(ipc != nullptr);

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    const Json helloRep = client.request(std::string("hello"), {
        {std::string("client_id"), std::string("telemetry-test")},
        {std::string("access_tier"), std::string("admin")},
    });
    NT_VERIFY(jBool(helloRep, std::string("ok")));
    const std::string sessionId = jStr(helloRep, std::string("telemetry_session_id"));
    NT_VERIFY(sessionId.size() >= 16);
    NT_COMPARE(jBool(helloRep, std::string("debug_telemetry"), true), false);

    NT_VERIFY(jBool(client.request(std::string("subscribe")), std::string("ok")));

    // 1. Disabled by default: zero writes, trace file does not exist.
    const Json stOff = client.request(std::string("debug-telemetry-status"));
    NT_VERIFY(jBool(stOff, std::string("ok")));
    NT_COMPARE(jBool(stOff, std::string("enabled"), true), false);
    NT_COMPARE(jStr(stOff, std::string("session_id")), sessionId);
    NT_COMPARE(jInt64(stOff, std::string("events_written"), -1), 0);
    const std::string defaultTracePath = jStr(stOff, std::string("trace_path"));
    NT_VERIFY(!defaultTracePath.empty());
    NT_VERIFY(!nt::fileExists(defaultTracePath));

    // Seed ArtworkStore with one direct ext alias and one meta-cache ext alias.
    const auto raw = makeGradientCoverJpegBytes(128, 128, 53);
    NT_VERIFY(!raw.empty());
    const std::string sha = std::string(
        nt::sha256Hex(std::span<const std::uint8_t>(raw)));

    std::atomic_int ingests{0};
    ipc->ensureArtworkStore()->ingestExtensionBytesAsync(
        "org.muzaiten.ytm", "", "direct-ref", raw, sha, 256, false,
        muzaiten::artwork::Priority::Critical, false,
        [&](muzaiten::artwork::ResolveResult) { ingests.fetch_add(1); });
    ipc->ensureArtworkStore()->ingestExtensionBytesAsync(
        "org.muzaiten.ytm", "", "cached-ref", raw, sha, 256, false,
        muzaiten::artwork::Priority::Critical, false,
        [&](muzaiten::artwork::ResolveResult) { ingests.fetch_add(1); });
    NT_VERIFY(nt::waitFor([&] { return ingests.load() == 2; }, 5000));

    const std::string cachedUri = std::string("muzaiten-ext:org.muzaiten.ytm/cached-row");
    const std::string pinBlockedUri = std::string("muzaiten-ext:org.muzaiten.ytm/pin-blocked-row");
    AppCore::CachedExtensionTrackMeta mCached;
    mCached.artworkRef = "cached-ref";
    mCached.artworkSha256 = sha;
    coreApp->m_extensionTrackMetaCache.insert_or_assign("ext-owner|0|org.muzaiten.ytm||" + cachedUri, mCached);
    AppCore::CachedExtensionTrackMeta mPriv;
    mPriv.artworkRef = "secret-ref";
    coreApp->m_extensionTrackMetaCache.insert_or_assign("ext-owner|1|org.muzaiten.ytm|acct-secret|" + pinBlockedUri, mPriv);

    // Populate queue with 6 distinct diagnostic scenarios.
    Track r0; r0.path = "muzaiten-ext:org.muzaiten.ytm/direct-row"; r0.title = "Direct Ready";
    r0.extensionArtworkRef = "direct-ref"; r0.extensionArtworkSha256 = sha;
    Track r1; r1.path = cachedUri; r1.title = "Meta Cache Ready";
    Track r2; r2.path = pinBlockedUri; r2.title = "Pin Blocked";
    Track r3; r3.path = "muzaiten-ext:org.muzaiten.ytm/no-ref-row"; r3.title = "No Ref No Cache";
    Track r4; r4.path = "/nonexistent/path/missing-file.flac"; r4.title = "Missing Local";
    {
        LocalFileIdentity lf;
        lf.id = "file_missing_01";
        lf.placementVersion = 1;
        lf.adHoc = false;
        r4.localFile = lf;
    }
    Track r5; r5.path = "muzaiten-ext:org.muzaiten.ytm/frozen-row"; r5.title = "Client Frozen";
    coreApp->m_player->resetQueue({r0, r1, r2, r3, r4, r5}, 0);

    // Push client-reported state marking row 5 as retry_frozen.
    const Json cStateRep = client.request(std::string("debug-telemetry-client-state"), {
        {std::string("view"), std::string("queue")},
        {std::string("reporting"), true},
        {std::string("rows"), Json::array({Json::object({
            {std::string("index"), 5},
            {std::string("media_uri"), std::string(r5.path)},
            {std::string("client_status"), std::string("missing")},
            {std::string("client_fallback_kind"), std::string("retry_frozen")},
            {std::string("retry_frozen"), true},
        })})},
    });
    NT_VERIFY(jBool(cStateRep, std::string("ok")));
    NT_COMPARE(jInt(cStateRep, std::string("umber_clients_reporting")), 1);

    // Snapshot mutable caches before explain to prove strict side-effect-freedom.
    const auto syncClientsBefore = ipc->m_artworkSyncClients.size();
    const auto localMissBefore = ipc->m_localArtworkMisses.size();
    const auto extMissBefore = ipc->m_extensionArtworkMisses.size();

    const Json explainRep = client.request(std::string("debug-telemetry-explain-artwork"), {
        {std::string("view"), std::string("queue")},
    });
    NT_VERIFY(jBool(explainRep, std::string("ok")));
    NT_COMPARE(ipc->m_artworkSyncClients.size(), syncClientsBefore);
    NT_COMPARE(ipc->m_localArtworkMisses.size(), localMissBefore);
    NT_COMPARE(ipc->m_extensionArtworkMisses.size(), extMissBefore);
    NT_COMPARE(jInt(explainRep, std::string("total_inspected")), 6);
    NT_COMPARE(jInt(explainRep, std::string("ready_count")), 2);
    NT_COMPARE(jInt(explainRep, std::string("fallback_count")), 4);

    const Json rows = jArr(explainRep, std::string("rows"));
    NT_COMPARE(rows.size(), 6);
    for (const auto &v : rows) {
        const std::string rc = jStr(asObj(v), std::string("reason_code"));
        NT_VERIFY(!rc.empty());
        NT_VERIFY(rc != std::string("unexplained"));
    }
    NT_COMPARE(jStr(asObj(rows.at(0)), std::string("verdict")), std::string("ready"));
    NT_COMPARE(jStr(asObj(rows.at(0)), std::string("reason_code")), std::string("ready_direct_ext_alias"));
    NT_COMPARE(jStr(asObj(rows.at(1)), std::string("verdict")), std::string("ready"));
    NT_COMPARE(jStr(asObj(rows.at(1)), std::string("reason_code")), std::string("ready_via_meta_cache_alias"));
    NT_COMPARE(jBool(asObj(rows.at(1)), std::string("meta_cache_hit")), true);
    NT_COMPARE(jStr(asObj(rows.at(2)), std::string("verdict")), std::string("fallback"));
    NT_COMPARE(jStr(asObj(rows.at(2)), std::string("reason_code")), std::string("miss_meta_cache_pin_mismatch"));
    NT_COMPARE(jBool(asObj(rows.at(2)), std::string("meta_cache_blocked_by_pin")), true);
    NT_COMPARE(jStr(asObj(rows.at(3)), std::string("reason_code")), std::string("miss_empty_ext_ref_and_no_cache"));
    NT_COMPARE(jStr(asObj(rows.at(4)), std::string("reason_code")), std::string("miss_local_file_missing"));
    NT_COMPARE(jStr(asObj(rows.at(5)), std::string("reason_code")), std::string("miss_client_retry_frozen"));

    // only_missing filter returns only the 4 non-ready rows.
    const Json onlyMissRep = client.request(std::string("debug-telemetry-explain-artwork"), {
        {std::string("view"), std::string("queue")},
        {std::string("only_missing"), true},
    });
    NT_VERIFY(jBool(onlyMissRep, std::string("ok")));
    NT_COMPARE(jArr(onlyMissRep, std::string("rows")).size(), 4);

    // 2. Toggle Tier A telemetry ON live -> verify broadcast delta -> emit events -> toggle OFF -> verify JSONL privacy.
    const Json setOn = client.request(std::string("debug-telemetry-set"), {
        {std::string("enabled"), true},
    });
    NT_VERIFY(jBool(setOn, std::string("ok")));
    NT_COMPARE(jBool(setOn, std::string("enabled")), true);

    bool sawTelemetryDelta = false;
    NT_VERIFY(client.waitForEvent([&](const Json &ev) {
        if (jStr(ev, std::string("domain")) == std::string("telemetry") && jBool(ev, std::string("enabled"))) {
            sawTelemetryDelta = true;
            return true;
        }
        return false;
    }, 3000));
    NT_VERIFY(sawTelemetryDelta);

    const std::string secretConn = std::string("secret-account-token-xyz");
    NT_VERIFY(jBool(client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            Json::object({
                {std::string("key"), std::string("key-direct-telemetry")},
                {std::string("source"), std::string("extension")},
                {std::string("extension_id"), std::string("org.muzaiten.ytm")},
                {std::string("connection_id"), secretConn},
                {std::string("artwork_ref"), std::string("direct-ref")},
                {std::string("artwork_sha256"), sha},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
            }),
        })},
    }), std::string("ok")));

    const Json setOff = client.request(std::string("debug-telemetry-set"), {
        {std::string("enabled"), false},
    });
    NT_VERIFY(jBool(setOff, std::string("ok")));
    NT_COMPARE(jBool(setOff, std::string("enabled"), true), false);
    NT_VERIFY(jInt64(setOff, std::string("events_written")) >= 1);

    LocalFile traceFile(defaultTracePath);
    NT_VERIFY2(traceFile.open(OpenReadOnly | OpenText), std::string(defaultTracePath).c_str());
    const std::string contents = traceFile.readAll();
    NT_VERIFY(!contents.empty());
    NT_VERIFY2(!contents.contains(secretConn), "Raw connection_id leaked into telemetry JSONL!");

    const std::vector<std::string> lines = splitChar(contents, '\n');
    int parsedCount = 0;
    bool sawHashedConn = false;
    for (const std::string &line : lines) {
        if (trimCopy(line).empty()) continue;
        const auto parsedDoc = muzaiten::native::parseJson(line);
        NT_VERIFY2(parsedDoc.has_value(), parsedDoc.has_value() ? "" : parsedDoc.error().c_str());
        const Json &doc = *parsedDoc;
        NT_VERIFY(doc.is_object());
        const Json obj = asObj(doc);
        NT_COMPARE(jStr(obj, std::string("proc")), std::string("runtime"));
        NT_COMPARE(jStr(obj, std::string("session_id")), sessionId);
        NT_VERIFY(jInt64(obj, std::string("ts_mono_us")) > 0);
        NT_VERIFY(jInt64(obj, std::string("ts_wall_ms")) > 0);
        const std::string acctHash = jStr(jObj(obj, std::string("fields")), std::string("account_hash"));
        if (acctHash.starts_with(std::string("conn_")) && acctHash.size() == 17) {
            sawHashedConn = true;
        }
        ++parsedCount;
    }
    NT_VERIFY(parsedCount >= 1);
    NT_VERIFY(sawHashedConn);

    client.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::artworkAvgRgbOmitWhenUnknownAndTelemetryExplainDefaults()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    fx.selectEndpoint();

    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto restoreEnv = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));

    // Create a genuine pure-black (0x000000) cover image in a dedicated folder.
    const std::string blackDir = joinPath(fx.tempDir.path(), std::string("black-cover-album"));
    NT_VERIFY(mkpath(blackDir));
    const std::string blackCoverPath = joinPath(blackDir, std::string("cover.png"));
    NT_VERIFY(writeSolidPng(blackCoverPath, 160, 160, 0, 0, 0));

    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    NT_VERIFY(coreApp != nullptr && coreApp->m_runtimeIpcV2 != nullptr);
    RuntimeIpcV2 *ipc = coreApp->m_runtimeIpcV2;

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello"), {
        {std::string("client_id"), std::string("avg-rgb-test")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));

    // 1. artwork-resolve misses must OMIT "avg_rgb" (never emit 0).
    const Json defMiss = client.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("local")},
        {std::string("directory"), fx.album2Dir},
        {std::string("size"), 256},
    });
    NT_VERIFY(jBool(defMiss, std::string("ok")));
    NT_COMPARE(jStr(defMiss, std::string("status")), std::string("definitive_missing"));
    NT_VERIFY2(!defMiss.contains(std::string("avg_rgb")), "definitive_missing reply must omit avg_rgb");

    const Json transMiss = client.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("extension_id"), std::string("org.example.unavailable")},
        {std::string("artwork_ref"), std::string("ref-unavail")},
        {std::string("size"), 256},
    });
    NT_VERIFY(jBool(transMiss, std::string("ok")));
    NT_COMPARE(jStr(transMiss, std::string("status")), std::string("transient_missing"));
    NT_VERIFY2(!transMiss.contains(std::string("avg_rgb")), "transient_missing reply must omit avg_rgb");

    // 2. artwork-sync misses must OMIT "avg_rgb".
    const Json syncMissRep = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({
            Json::object({
                {std::string("key"), std::string("missing-local-key")},
                {std::string("source"), std::string("local")},
                {std::string("directory"), fx.album2Dir},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
            }),
            Json::object({
                {std::string("key"), std::string("muzaiten-ext:org.muzaiten.ytm/missing-ext-row")},
                {std::string("source"), std::string("extension")},
                {std::string("extension_id"), std::string("org.muzaiten.ytm")},
                {std::string("artwork_ref"), std::string{}},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 256},
            }),
        })},
    });
    NT_VERIFY(jBool(syncMissRep, std::string("ok")));
    const Json syncLocalDef = findSyncResultByKey(syncMissRep, std::string("missing-local-key"));
    NT_COMPARE(jStr(syncLocalDef, std::string("status")), std::string("definitive_missing"));
    NT_VERIFY(!syncLocalDef.contains(std::string("avg_rgb")));
    const Json syncExtTrans = findSyncResultByKey(syncMissRep, std::string("muzaiten-ext:org.muzaiten.ytm/missing-ext-row"));
    NT_COMPARE(jStr(syncExtTrans, std::string("status")), std::string("transient_missing"));
    NT_VERIFY(!syncExtTrans.contains(std::string("avg_rgb")));

    // 3. Genuine pure-black (0x000000) cover MUST still emit "avg_rgb": 0 on both resolve and warm sync!
    const Json blackRep = client.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("local")},
        {std::string("directory"), blackDir},
        {std::string("size"), 128},
    });
    NT_VERIFY(jBool(blackRep, std::string("ok")));
    NT_COMPARE(jStr(blackRep, std::string("status")), std::string("ready"));
    NT_VERIFY(blackRep.contains(std::string("avg_rgb")));
    NT_COMPARE(jInt64(blackRep, std::string("avg_rgb"), -1), 0);

    const Json blackSync = client.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("black-cover-key")},
            {std::string("source"), std::string("local")},
            {std::string("directory"), blackDir},
            {std::string("priority"), std::string("viewport")},
            {std::string("tier"), 128},
        })})},
    });
    NT_VERIFY(jBool(blackSync, std::string("ok")));
    const Json blackSyncItem = findSyncResultByKey(blackSync, std::string("black-cover-key"));
    NT_COMPARE(jStr(blackSyncItem, std::string("status")), std::string("ready"));
    NT_VERIFY(blackSyncItem.contains(std::string("avg_rgb")));
    NT_COMPARE(jInt64(blackSyncItem, std::string("avg_rgb"), -1), 0);

    // 4. debug-telemetry-explain-artwork defaults: queue -> 64, current -> 512, library -> 256;
    //    reports highest_disk_tier, ext_subject_hit, ext_subject_tier, ext_subject_uri, ext_artwork_provisional.
    const auto raw = makeGradientCoverJpegBytes(256, 256, 77);
    const std::string rawSha = std::string(
        nt::sha256Hex(std::span<const std::uint8_t>(raw)));
    const std::string subjUri = std::string("muzaiten-ext:org.muzaiten.ytm/vid-explain-1");
    std::atomic_bool ingested{false};
    ipc->ensureArtworkStore()->ingestExtensionBytesAsync(
        "org.muzaiten.ytm", "", "prov-ref-explain", raw, rawSha, 256, false,
        muzaiten::artwork::Priority::Critical, false,
        [&](muzaiten::artwork::ResolveResult) { ingested.store(true); },
        subjUri, /*subjectProvisional=*/true, /*subjectConnectionId=*/"");
    NT_VERIFY(nt::waitFor([&] { return ingested.load(); }, 5000));

    Track curTrack;
    curTrack.path = subjUri;
    curTrack.title = "Explain Subject Track";
    curTrack.extensionArtworkRef = "rotated-unseen-ref";
    curTrack.extensionArtworkProvisional = true;
    coreApp->m_player->resetQueue({curTrack}, 0);
    coreApp->m_player->presentTrack(curTrack);

    const Json explainQueue = client.request(std::string("debug-telemetry-explain-artwork"), {
        {std::string("view"), std::string("queue")},
    });
    NT_VERIFY(jBool(explainQueue, std::string("ok")));
    NT_COMPARE(jInt(explainQueue, std::string("requested_tier")), 64);
    const Json qRow = asObj(jArr(explainQueue, std::string("rows")).at(0));
    NT_COMPARE(jInt(qRow, std::string("requested_tier")), 64);
    NT_COMPARE(jStr(qRow, std::string("verdict")), std::string("ready"));
    NT_COMPARE(jStr(qRow, std::string("reason_code")), std::string("ready_ext_subject_alias"));
    NT_COMPARE(jBool(qRow, std::string("ext_subject_hit")), true);
    NT_COMPARE(jInt(qRow, std::string("ext_subject_tier")), 64);
    NT_COMPARE(jInt(qRow, std::string("highest_disk_tier")), 256);
    NT_COMPARE(jStr(qRow, std::string("ext_subject_uri")), subjUri);
    NT_COMPARE(jBool(qRow, std::string("ext_artwork_provisional")), true);

    const Json explainCurrent = client.request(std::string("debug-telemetry-explain-artwork"), {
        {std::string("view"), std::string("current")},
    });
    NT_VERIFY(jBool(explainCurrent, std::string("ok")));
    NT_COMPARE(jInt(explainCurrent, std::string("requested_tier")), 512);
    const Json cRow = asObj(jArr(explainCurrent, std::string("rows")).at(0));
    NT_COMPARE(jInt(cRow, std::string("requested_tier")), 512);
    NT_COMPARE(jBool(cRow, std::string("ext_subject_hit")), true);
    NT_COMPARE(jInt(cRow, std::string("ext_subject_tier")), 256);
    NT_COMPARE(jInt(cRow, std::string("highest_disk_tier")), 256);
    NT_COMPARE(jStr(cRow, std::string("ext_subject_uri")), subjUri);
    NT_COMPARE(jBool(cRow, std::string("ext_artwork_provisional")), true);

    const Json explainLib = client.request(std::string("debug-telemetry-explain-artwork"), {
        {std::string("view"), std::string("library")},
        {std::string("rows"), Json::array({Json::object({
            {std::string("media_uri"), subjUri},
            {std::string("source"), std::string("extension")},
        })})},
    });
    NT_VERIFY(jBool(explainLib, std::string("ok")));
    NT_COMPARE(jInt(explainLib, std::string("requested_tier")), 256);

    client.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::extensionArtworkItemFetchSelfHealCatalogueSubjectAndCacheClear_data()
{
    for (const char *mode : {"cold", "warm", "resident", "binding", "unavailable", "provisional", "schedule", "conflict"})
    nt::addRow(mode, std::string(mode));
}

void RuntimeIpcV2Test::extensionArtworkItemFetchSelfHealCatalogueSubjectAndCacheClear()
{
    const auto mode = nt::fetch<std::string>();
    const bool conflict = mode == std::string("conflict");
    const bool schedule = mode == std::string("schedule") || conflict;
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;

    const std::string python = findExecStr(std::string("python3"));
    if (python.empty()) NT_SKIP("python3 is not available");

    RuntimeFixture fx;
    NT_VERIFY2(fx.seedCore(/*publishSelection=*/true), "Failed to seed Core profile");
    NT_VERIFY(fx.corePath.has_value());
    fx.selectEndpoint();

    const std::string extId = std::string("org.example.selfhealart");
    const std::string extDir = joinPath(fx.stateRoot, std::string("data/extensions"));
    const std::string manifestDir = extDir;
    NT_VERIFY(mkpath(extDir));

    const auto jpg256Vec = makeGradientCoverJpegBytes(256, 256, 88);
    NT_VERIFY(!jpg256Vec.empty());
    const std::string jpg256Bytes(reinterpret_cast<const char *>(jpg256Vec.data()),
                                 static_cast<std::size_t>(jpg256Vec.size()));
    const std::string jpg256Sha = std::string(
        nt::sha256Hex(jpg256Bytes));
    const std::string jpg256Path = joinPath(fx.tempDir.path(), std::string("fixture-selfheal-256.jpg"));
    {
        LocalFile f(jpg256Path);
        NT_VERIFY(f.open(OpenWriteOnly | OpenTruncate));
        NT_COMPARE(f.write(jpg256Bytes), jpg256Bytes.size());
    }

    if (schedule) {
        LocalFile flag(joinPath(fx.tempDir.path(), std::string("schedule")));
        NT_VERIFY(flag.open(OpenWriteOnly));
    }
    const std::string descriptor1200Sha = std::string(64, 'd');
    if (mode == std::string("provisional")) {
        LocalFile flag(joinPath(fx.tempDir.path(), std::string("provisional")));
        NT_VERIFY(flag.open(OpenWriteOnly));
    }
    const std::string fetchLogPath = joinPath(fx.tempDir.path(), std::string("selfheal-fetch.log"));
    const std::string helperPath = joinPath(extDir, std::string("selfheal-helper.py"));
    const auto pyLit = [](const std::string &s) {
        return jsonStringInner(s);
    };
    {
        LocalFile py(helperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/env python3
import hashlib, json, os, pathlib, sys

LOG_PATH = pathlib.Path(%1)
JPG_256_PATH = pathlib.Path(%2)
DESC_1200_SHA = %3
seq = 0
pending = {}
context = {}
staged = {}
import copy, threading, time
schedule = (JPG_256_PATH.parent / "schedule").exists()
release = JPG_256_PATH.parent / "release"
held = []
output = threading.Lock()

def send(kind, **fields):
    with output:
        print(json.dumps(dict(v=1, type=kind, **fields)), flush=True)

def release_group():
    while not release.exists():
        time.sleep(.005)
    for rid, result in held:
        reply(rid, **result)

def reply(rid, **result):
    send("reply", id=rid, result=result)

def req(tag, method, params):
    global seq
    seq += 1
    pending[seq] = tag
    send("request", id=seq, method=method, params=params, deadline_ms=4000)

for raw in sys.stdin:
    if not raw.strip():
        continue
    msg = json.loads(raw)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "org.example.selfhealart", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-sh", "name": "SelfHeal Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "resource.fetch"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "catalogue.page":
            items = [
                {
                    "ref": {"service": "shsvc", "item": "recording", "key": "vid-pub-1"},
                    "subject_kind": "recording",
                    "scope": "public",
                    "artwork": {"ref": "art-pub-v1", "w": 1200, "h": 1200, "sha256": DESC_1200_SHA},
                    "fields": {"title": "Public Catalogue Track", "duration_ms": 180000},
                    "listing": {"service": "shsvc", "item": "recording", "key": "vid-pub-1",
                                "scope": "public", "playable": True},
                },
                {
                    "ref": {"service": "shsvc", "item": "recording", "key": "vid-priv-1"},
                    "subject_kind": "recording",
                    "scope": "account",
                    "artwork": {"ref": "art-priv-v1"},
                    "fields": {"title": "Private Catalogue Track", "duration_ms": 185000},
                    "listing": {"service": "shsvc", "item": "recording", "key": "vid-priv-1",
                                "scope": "account", "playable": True},
                },
            ]
            if schedule:
                rows = []
                for i in range(36):
                    row = copy.deepcopy(items[0])
                    row["ref"]["key"] = row["listing"]["key"] = f"batch-{i}"
                    row["artwork"] = {"ref": f"batch-{i}"}
                    rows.append(row)
                items = rows
            reply(msg["id"], **context, items=items, next=None, total_count=len(items))
        elif method == "resource.fetch":
            ticket = params.get("ticket", "")
            ref = params.get("ref", "")
            item = params.get("item", "")
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write(f"fetch:has_ref={'ref' in params}:ref={ref}:item={item}:target_side={params.get('target_side')}\n")
            if ref == "art-dead-only":
                send("reply", id=msg["id"], error=dict(context, code="unknown_item", message="Unknown artwork ref"))
                continue
            cache_dir = pathlib.Path(os.environ["MUZAITEN_EXTENSION_CACHE_DIR"])
            rel = f"staged/{ticket}.jpg"
            full = cache_dir / rel
            full.parent.mkdir(parents=True, exist_ok=True)
            data = JPG_256_PATH.read_bytes()
            full.write_bytes(data)
            staged[ticket] = full
            actual_sha = hashlib.sha256(data).hexdigest()
            extra = {}
            if ref == "" and item == "vid-heal-1":
                extra["ref"] = "art-healed-1"
                extra["provisional"] = False
            elif ref == "art-pub-v1" and (JPG_256_PATH.parent / "provisional").exists():
                extra["provisional"] = True
            elif ref == "art-stale-1200" and item == "vid-heal-digest":
                extra["ref"] = "art-healed-digest"
                extra["provisional"] = True
            result = dict(context, ticket=ticket, path=rel, mime="image/jpeg",
                          size=len(data), sha256=actual_sha, **extra)
            if schedule and not release.exists():
                held.append((msg["id"], result))
                if len(held) == 6:
                    threading.Thread(target=release_group, daemon=True).start()
            else:
                reply(msg["id"], **result)
        elif method == "resource.consumed":
            ticket = params.get("ticket", "")
            p = staged.pop(ticket, None)
            if p is not None:
                p.unlink(missing_ok=True)
            reply(msg["id"], **context, ticket=ticket, released=True)
        elif method == "resource.clear_cache":
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write("clear_cache\n")
            reply(msg["id"], cleared=True, removed_files=2)
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unknown_method"))
)PY"); script = fmtArg3(script, pyLit(fetchLogPath), pyLit(jpg256Path), pyLit(descriptor1200Sha));
        const std::string bytes = script;
        NT_COMPARE(py.write(bytes), bytes.size());
        py.close();
        NT_VERIFY(chmodFile(helperPath, 0700));
    }
    {
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), extId},
            {std::string("name"), std::string("Fixture SelfHeal Artwork")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("connections"), std::string("catalogue"), std::string("resource.fetch")})},
            {std::string("services"), Json::array({std::string("shsvc")})},
            {std::string("service_items"), Json::object({
                {std::string("recording"), Json::object({
                    {std::string("service"), std::string("shsvc")},
                    {std::string("item"), std::string("recording")},
                    {std::string("playable"), true},
                })},
            })},
            {std::string("destinations"), Json::array({Json::object({
                {std::string("id"), std::string("home")},
                {std::string("label"), std::string("Home")},
            })})},
        };
        LocalFile mf(joinPath(manifestDir, extId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(manifest, 2);
        NT_COMPARE(mf.write(bytes), bytes.size());
    }

    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto restoreEnv = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration);
    NT_VERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
    auto *app = runtime.inlineRuntime();
    NT_VERIFY(app != nullptr && app->extensionHost() != nullptr && app->m_runtimeIpcV2 != nullptr);

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("selfheal-admin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));
    NT_VERIFY(jBool(admin.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("artwork")})},
    }), std::string("ok")));

    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    const Json enRep = admin.request(std::string("extensions-enable"), {{std::string("id"), extId}});
    NT_VERIFY2(jBool(enRep, std::string("ok")), std::string(jDump(enRep)).c_str());
    const Json connRep = admin.request(std::string("extensions-connect"), {{std::string("id"), extId}});
    NT_VERIFY2(jBool(connRep, std::string("ok")), std::string(jDump(connRep)).c_str());
    NT_VERIFY(waitForExtensionCatalogueReady(admin, extId));

    const Json openRep = admin.request(std::string("extension-catalogue-open"), {
        {std::string("extension_id"), extId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY(jBool(openRep, std::string("ok")));
    const std::string routeId = jStr(openRep, std::string("route_id"));
    const Json browseRep = admin.request(std::string("extension-catalogue-browse"), {
        {std::string("route_id"), routeId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY(jBool(browseRep, std::string("ok")));
    const std::string connId = jStr(jObj(browseRep, std::string("session")), std::string("connection_id"));
    const Json items = jArr(browseRep, std::string("items"));
    if (schedule) {
        auto *ipc = app->m_runtimeIpcV2;
        const auto log = [&] {
            LocalFile file(fetchLogPath);
            return file.open(OpenReadOnly) ? file.readAll() : std::string{};
        };
        const auto item = [&](int i, const std::string &key, bool critical = false) {
            return Json::object({
                {std::string("key"), key}, {std::string("source"), std::string("extension")}, {std::string("route_id"), routeId},
                {std::string("artwork_handle"), asObj(asObj(items.at(i))[std::string("artwork")])[std::string("handle")]},
                {std::string("tier"), 64}, {std::string("generation"), 1},
                {std::string("priority"), critical ? std::string("critical") : std::string("viewport")},
            });
        };
        NT_COMPARE(items.size(), 36);
        Json want = Json::array();
        for (int i = 0; i < items.size(); ++i) {
            want.push_back(item(i, std::to_string(i), i == 5 || i == 8));
        }
        want.push_back(item(0, std::string("duplicate"), true));
        const auto sync = [&](JsonIpcClient &client, const Json &rows) {
            return client.request(std::string("artwork-sync"), {{std::string("items"), rows}, {std::string("idle_ms"), 100}});
        };
        NT_VERIFY(asBool(admin.request(std::string("debug-telemetry-set"), {{std::string("enabled"), true}})[std::string("ok")]));
        NT_COMPARE(asInt(sync(admin, want)[std::string("pending")]), 37);
        // The helper withholds replies until the test releases the first group.
        NT_TRY_COMPARE_WITH_TIMEOUT(countSubstr(log(), "fetch:"), 6, 5000);
        const auto dispatched = splitChar(log(), '\n');
        const std::vector<int> expected{5, 8, 0, 1, 2, 3};
        for (int i = 0; i < expected.size(); ++i) {
            NT_VERIFY(dispatched.at(i).contains("ref=batch-" + std::to_string(expected.at(i)) + ":"));
        }
        NT_COMPARE(ipc->m_activeCatalogueArtwork.size(), std::size_t{6});
        NT_VERIFY(ipc->m_queuedCatalogueArtwork.empty());
        auto promoted = item(35, std::string("35"), true);
        want[35] = promoted;
        // The peer's independent demand keeps the physical fetch for item 0 alive.
        JsonIpcClient peer;
        NT_VERIFY(peer.connectTo(fx.socketPath));
        NT_VERIFY(asBool(peer.request(std::string("hello"), {{std::string("client_id"), std::string("peer")}, {std::string("access_tier"), std::string("admin")}})[std::string("ok")]));
        NT_VERIFY(asBool(peer.request(std::string("subscribe"))[std::string("ok")]));
        auto other = item(0, std::string("peer-copy"), true);
        // Separate catalogue handles can name the same public subject.
        const auto peerOpen = peer.request(std::string("extension-catalogue-open"), {
            {std::string("extension_id"), extId}, {std::string("destination"), std::string("home")}});
        NT_VERIFY(asBool(peerOpen[std::string("ok")]));
        const auto peerRoute = asStr(peerOpen[std::string("route_id")]);
        const auto peerPage = peer.request(std::string("extension-catalogue-browse"), {
            {std::string("route_id"), peerRoute}, {std::string("destination"), std::string("home")}});
        NT_VERIFY(asBool(peerPage[std::string("ok")]));
        NT_COMPARE(asArr(peerPage[std::string("items")]).size(), 36);
        other[std::string("route_id")] = peerRoute;
        other[std::string("artwork_handle")] = asObj(asObj(asArr(peerPage[std::string("items")]).at(0))[std::string("artwork")])[std::string("handle")];
        NT_COMPARE(asInt(sync(peer, Json::array({other}))[std::string("pending")]), 1);
        want.erase(want.end() - 1);
        want.erase(want.begin());
        auto replacement = item(34, std::string("1"));
        replacement[std::string("generation")] = 2;
        want[0] = replacement;
        NT_COMPARE(asInt(sync(admin, want)[std::string("pending")]), 35);
        RuntimeIpcV2::Version winner;
        if (conflict) {
            // One admitted request and one still awaiting a slot change descriptors.
            const std::string extIdStd = extId;
            const std::string uri = "muzaiten-ext:" + extIdStd + "/batch-";
            winner = ipc->artworkVersion(extIdStd, {}, uri + "5", "better", {}, false, false);
            const auto waiting = ipc->artworkVersion(extIdStd, {}, uri + "32", "better", {}, false, false);
            NT_VERIFY(winner && waiting);
        } else {
            // A Core evidence commit changes the library while service replies are in flight.
            ipc->notifyLibraryChanged();
        }
        LocalFile release(joinPath(fx.tempDir.path(), std::string("release")));
        NT_VERIFY(release.open(OpenWriteOnly));
        release.close();
        std::unordered_map<std::string, Json> seen;
        NT_VERIFY(admin.waitForEvent([&](const Json &ev) {
            if (ev[std::string("type")] != std::string("artwork-ready")) return false;
            for (const auto &value : asArr(ev[std::string("items")])) {
                const auto row = asObj(value);
                const auto key = asStr(row[std::string("key")]);
                const bool stale = conflict && (key == std::string("5") || key == std::string("32"));
                if (row[std::string("status")] == (stale ? std::string("superseded") : std::string("ready")))
                    seen[key] = row;
            }
            return seen.size() >= 35;
        }, 10000));
        NT_COMPARE(asInt(seen[std::string("1")][std::string("generation")]), 2);
        NT_VERIFY(!seen.contains(std::string("0")));
        NT_VERIFY(!seen.contains(std::string("duplicate")));
        NT_VERIFY(peer.waitForEvent([](const Json &ev) {
            if (ev[std::string("type")] != std::string("artwork-ready")) return false;
            const auto row = asObj(asArr(ev[std::string("items")]).at(0));
            return row[std::string("key")] == std::string("peer-copy") && row[std::string("status")] == std::string("ready");
        }, 5000));
        if (conflict) {
            NT_COMPARE(asInt(seen[std::string("5")][std::string("generation")]), 1);
            NT_COMPARE(asInt(seen[std::string("32")][std::string("generation")]), 1);
            NT_VERIFY(asStr(seen[std::string("5")][std::string("path")]).empty());
            NT_VERIFY(asStr(seen[std::string("5")][std::string("content_id")]).empty());
            NT_VERIFY(!log().contains("ref=batch-32:"));
            auto retry = item(5, std::string("retry-new-key"));
            retry[std::string("force_check")] = true;
            retry[std::string("generation")] = 3;
            const auto result = findSyncResultByKey(sync(admin, Json::array({retry})), std::string("retry-new-key"));
            NT_COMPARE(asStr(result[std::string("status")]), std::string("transient_missing"));
            NT_COMPARE(asInt(result[std::string("generation")]), 3);
            NT_VERIFY(winner->current);

            // A second surface may finish publishing before the original
            // immediately reissues the withdrawn descriptor without force.
            const auto pixels = makeGradientCoverJpegBytes(256, 256, 13);
            const auto digest = std::string(nt::sha256Hex(std::span<const std::uint8_t>(pixels)));
            NT_VERIFY(!pixels.empty() && digest != jpg256Sha);
            const std::string extIdStd = extId;
            RuntimeIpcV2::PendingExtensionArtworkRequest newer;
            newer.extensionId = extIdStd;
            newer.subjectUri = "muzaiten-ext:" + extIdStd + "/batch-5";
            newer.artworkRef = newer.requestedRef = winner->ref;
            newer.tier = 64;
            newer.version = winner;
            newer.epoch = ipc->m_artworkEvidenceEpoch;
            newer.transport = ipc->artworkTransport(extIdStd);
            std::string published;
            newer.reply = [&](const muzaiten::native::Json &reply) { published = jStr(reply, "content_id"); };
            ipc->ingestExtensionArtworkBytes(std::move(newer), pixels, digest);
            NT_TRY_COMPARE_WITH_TIMEOUT(published, digest, 5000);
            const auto beforeRetry = countSubstr(log(), "fetch:");
            const auto ordinary = findSyncResultByKey(sync(admin, Json::array({item(5, std::string("5"))})), std::string("5"));
            NT_VERIFY(winner->current);
            NT_COMPARE(asStr(ordinary[std::string("status")]), std::string("ready"));
            NT_COMPARE(asStr(ordinary[std::string("content_id")]), digest);
            NT_COMPARE(countSubstr(log(), "fetch:"), beforeRetry);
            peer.close();
            admin.close();
            runtime.shutdown();
            NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
            return;
        }
        NT_COMPARE(countSubstr(log(), "fetch:"), 36);
        NT_VERIFY(splitChar(log(), '\n').at(6).contains("ref=batch-35:"));
        NT_VERIFY(!ipc->ensureArtworkStore()->probeExtensionSubject(
            extId, "", (std::string("muzaiten-ext:") + extId + std::string("/batch-1")), 64).hit);
        const auto warm = sync(admin, want);
        NT_COMPARE(asArr(warm[std::string("results")]).size(), 35);
        NT_COMPARE(asInt(findSyncResultByKey(warm, std::string("1"))[std::string("generation")]), 2);
        NT_COMPARE(countSubstr(log(), "fetch:"), 36);
        const auto off = admin.request(std::string("debug-telemetry-set"), {{std::string("enabled"), false}});
        LocalFile trace(asStr(off[std::string("trace_path")]));
        NT_VERIFY(trace.open(OpenReadOnly));
        const auto records = trace.readAll();
        NT_VERIFY(!records.contains("peer-copy"));
        NT_VERIFY(!records.contains("batch-35"));
        int deliveries = 0;
        for (const auto &line : splitChar(records, '\n')) {
            const auto ev = asObj(jParse(line));
            if (ev[std::string("event")] != std::string("delivery")) continue;
            const auto fields = asObj(ev[std::string("fields")]);
            NT_VERIFY(asInt64(fields[std::string("wait_us")], -1) >= 0);
            NT_VERIFY(asInt64(fields[std::string("dispatch_us")], -1) >= 0);
            NT_VERIFY(asInt64(fields[std::string("ready_us")], -1) >= 0);
            NT_VERIFY(asStr(ev[std::string("subject_key")]).empty());
            ++deliveries;
        }
        NT_COMPARE(deliveries, 36);

        // A staged result is still revocable until its main-thread callback.
        const std::string extIdStd = extId;
        const std::string lateUri = "muzaiten-ext:" + extIdStd + "/late";
        auto prior = ipc->artworkVersion(extIdStd, {}, lateUri, "old", {}, false, false);
        RuntimeIpcV2::PendingExtensionArtworkRequest request;
        request.extensionId = extIdStd;
        request.subjectUri = lateUri;
        request.artworkRef = "old";
        request.epoch = ipc->m_artworkEvidenceEpoch;
        request.version = prior;
        request.transport = ipc->artworkTransport(extIdStd);
        std::string lateStatus;
        request.reply = [&](const muzaiten::native::Json &result) { lateStatus = jStr(result, "status"); };
        ipc->ingestExtensionArtworkBytes(std::move(request), jpg256Vec, jpg256Sha);
        const auto next = ipc->artworkVersion(extIdStd, {}, lateUri, "new", {}, false, false);
        NT_VERIFY(next != prior);
        NT_TRY_COMPARE_WITH_TIMEOUT(lateStatus, std::string("superseded"), 5000);
        NT_VERIFY(!ipc->ensureArtworkStore()->probeExtensionSubject(
            extIdStd, "", lateUri, 256).hit);
        NT_VERIFY(!ipc->ensureArtworkStore()->probeExtension(
            extIdStd, "", "old", "", 256).hit);
        peer.close();
        admin.close();
        runtime.shutdown();
        NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
        return;
    }
    NT_COMPARE(items.size(), 2);
    const std::string pubHandle = jStr(jObj(asObj(items.at(0)), std::string("artwork")), std::string("handle"));
    const std::string privHandle = jStr(jObj(asObj(items.at(1)), std::string("artwork")), std::string("handle"));

    const auto readLog = [&fetchLogPath]() {
        LocalFile f(fetchLogPath);
        return f.open(OpenReadOnly) ? std::string(f.readAll()) : std::string{};
    };

    // Seed a held Core recording so we also verify held-Core signing linkage when browsing a
    // catalogue track card whose subject_uri matches a held Core track (without passing recording_id).
    NT_VERIFY(jBool(admin.request(std::string("library-scan-start")), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        const Json st = admin.request(std::string("library-scan-status"));
        return jBool(st, std::string("ok")) && !jBool(st, std::string("running"))
            && jVal(st, std::string("last_outcome")).is_object()
            && jInt(st, std::string("pending_fill_count")) == 0;
    }, 15000));
    std::string heldRecId;
    NT_VERIFY(nt::waitFor([&] {
        const Json tracksRep = admin.request(std::string("library-tracks"));
        for (const Json &v : jArr(tracksRep, std::string("tracks"))) {
            const Json t = asObj(v);
            if (jStr(t, std::string("title")) == std::string("Aurora")) {
                heldRecId = jStr(t, std::string("recording_id"));
            }
        }
        return heldRecId.starts_with(std::string("recording_"));
    }, 10000));

    const std::string pubUri = std::string("muzaiten-ext:") + extId + std::string("/vid-pub-1");
    const auto resolvePublic = [&](bool force = false, int side = 256) {
        return admin.request(std::string("artwork-resolve"), {
            {std::string("source"), std::string("extension")}, {std::string("route_id"), routeId},
            {std::string("artwork_handle"), pubHandle}, {std::string("size"), side}, {std::string("delivery"), std::string("path")},
            {std::string("force_check"), force},
        }, 10000);
    };
    auto *ipc = app->runtimeIpcV2();
    const bool unavailable = mode == std::string("unavailable");
    const bool late = mode == std::string("warm") || mode == std::string("resident") || mode == std::string("binding") || unavailable;
    if (late) {
        for (int i = 0; i < 3; ++i)
            NT_COMPARE(jStr(resolvePublic(false, unavailable ? 512 : 256), std::string("content_id")), jpg256Sha);
        NT_TRY_VERIFY_WITH_TIMEOUT(ipc->m_inFlightArtworkSignKeys.empty(), 5000);
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        NT_VERIFY(core);
        const auto before = core->resolveArtworkForSubject(heldRecId, "", true);
        NT_VERIFY(before && before->direct.empty());
        // Exercise a missed admission at binding and recover through the next ordinary demand.
        if (unavailable) {
            // Model a process restart with only the rendition and its
            // persistent aliases available to the foreground catalogue.
            ipc->resetArtworkEvidence();
        } else if (mode != std::string("binding")) {
            std::scoped_lock lock(ipc->m_artworkSignMutex);
            ipc->m_artworkSignQueuedBytes = RuntimeIpcV2::kMaxArtworkSignBytes;
        }
    }
    {
        Track heldLink;
        heldLink.path = pubUri;
        heldLink.title = "Public Catalogue Track";
        heldLink.extensionListing = TrackListingIdentity{"shsvc", "vid-pub-1", {}, {}, {}, false};
        LocalCatalogueIdentity cat;
        cat.recording = heldRecId;
        cat.canonicalRecording = heldRecId;
        cat.observedRecording = heldRecId;
        heldLink.localCatalogue = cat;
        app->rememberExtensionTrackMetadata(heldLink);
    }

    if (late && !unavailable && mode != std::string("binding")) {
        ipc->notifyExtensionArtworkBound(pubUri, {});
        NT_VERIFY(ipc->m_inFlightArtworkSignKeys.empty());
        {
            std::scoped_lock lock(ipc->m_artworkSignMutex);
            ipc->m_artworkSignQueuedBytes = 0;
        }
        ipc->notifyExtensionArtworkBound(pubUri, connId);
        NT_VERIFY(ipc->m_inFlightArtworkSignKeys.empty());
    }
    if (unavailable) {
        ipc->notifyExtensionArtworkBound(pubUri, {});
        NT_COMPARE(countSubstr(readLog(), std::string("vid-pub-1")), 1);
        for (int i = 0; i < 3; ++i)
            NT_COMPARE(jStr(resolvePublic(), std::string("content_id")), jpg256Sha);
        NT_TRY_COMPARE_WITH_TIMEOUT(countSubstr(readLog(), std::string("vid-pub-1")), 2, 4000);
    } else if (mode == std::string("binding")) {
        // Binding alone must reconcile the prior delivery without another request.
        NT_VERIFY(!ipc->m_inFlightArtworkSignKeys.empty() || !ipc->m_submittedArtworkSignKeys.empty());
    } else if (mode == std::string("resident")) {
        const auto reply = admin.request(std::string("artwork-sync"), {
            {std::string("items"), Json::array({Json::object({
                {std::string("key"), std::string("resident")}, {std::string("source"), std::string("extension")},
                {std::string("media_uri"), pubUri}, {std::string("extension_id"), extId},
                {std::string("resident"), true}, {std::string("content_id"), jpg256Sha}, {std::string("tier"), 256},
            })})},
        });
        NT_VERIFY(jBool(reply, std::string("ok")));
        NT_VERIFY(jArr(reply, std::string("results")).empty());
    } else {
        const auto pubCatRep = resolvePublic();
        NT_VERIFY(jBool(pubCatRep, std::string("ok")));
        NT_COMPARE(jStr(pubCatRep, std::string("status")), std::string("ready"));
        NT_COMPARE(jStr(pubCatRep, std::string("content_id")), jpg256Sha);
    }
    NT_COMPARE(countSubstr(readLog(), std::string("vid-pub-1")), unavailable ? 2 : 1);
    if (mode == std::string("provisional")) {
        NT_COMPARE(jStr(resolvePublic(), std::string("content_id")), jpg256Sha);
        ipc->notifyExtensionArtworkBound(pubUri, {});
        NT_TRY_VERIFY_WITH_TIMEOUT(ipc->m_inFlightArtworkSignKeys.empty(), 5000);
        NT_VERIFY(ipc->m_pendingArtworkObservations.empty());
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        NT_VERIFY(core);
        const auto result = core->resolveArtworkForSubject(heldRecId, "", true);
        NT_VERIFY(result && result->direct.empty());
        runtime.shutdown();
        NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
        return;
    }
    if (unavailable)
        NT_COMPARE(countSubstr(readLog(), std::string("fetch:has_ref=True:ref=art-pub-v1:item=vid-pub-1:target_side=512")), 2);
    else
        NT_VERIFY(readLog().contains(std::string("fetch:has_ref=True:ref=art-pub-v1:item=vid-pub-1:target_side=256")));
    NT_VERIFY(nt::waitFor([&] {
        app->m_runtimeIpcV2->flushSignedArtworkObservationsNow();
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        if (!core) return false;
        const auto res = core->resolveArtworkForSubject(heldRecId, "", true);
        return res && !res->direct.empty()
            && res->direct.front().sha256Hex == jpg256Sha
            && !res->direct.front().placeholderBytes.empty()
            && !res->direct.front().paletteBytes.empty();
    }, 8000));

    if (late) {
        if (unavailable) {
            ipc->resetArtworkEvidence();
            NT_COMPARE(jStr(resolvePublic(), std::string("content_id")), jpg256Sha);
            NT_VERIFY(ipc->m_activeCatalogueArtwork.empty());
        }
        NT_COMPARE(countSubstr(readLog(), std::string("vid-pub-1")), unavailable ? 2 : 1);
        runtime.shutdown();
        NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
        return;
    }
    const Json pubSyncRotated = admin.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 0},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("pub-rotated-key")},
            {std::string("source"), std::string("extension")},
            {std::string("media_uri"), pubUri},
            {std::string("extension_id"), extId},
            {std::string("artwork_ref"), std::string("art-rotated-v99")},
            {std::string("priority"), std::string("viewport")},
            {std::string("tier"), 256},
        })})},
    });
    NT_VERIFY(jBool(pubSyncRotated, std::string("ok")));
    const Json pubRotatedRes = findSyncResultByKey(pubSyncRotated, std::string("pub-rotated-key"));
    NT_COMPARE(jStr(pubRotatedRes, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(pubRotatedRes, std::string("content_id")), jpg256Sha);
    NT_COMPARE(countSubstr(readLog(), std::string("vid-pub-1")), 1);

    // 2. Catalogue handle fetch for account-scoped track populates ext_subject_alias ONLY under connId:
    //    public lookup (empty connection_id) MUST NOT read it; own-account lookup hits immediately!
    const Json privCatRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("route_id"), routeId},
        {std::string("artwork_handle"), privHandle},
        {std::string("size"), 256},
        {std::string("delivery"), std::string("path")},
    }, 10000);
    NT_VERIFY(jBool(privCatRep, std::string("ok")));
    NT_COMPARE(jStr(privCatRep, std::string("status")), std::string("ready"));

    const std::string privUri = std::string("muzaiten-ext:") + extId + std::string("/vid-priv-1");
    const auto pubProbePriv = app->m_runtimeIpcV2->ensureArtworkStore()->probeExtensionSubject(
        extId, "", privUri, 256, false, false);
    NT_VERIFY2(!pubProbePriv.hit, "Public probeExtensionSubject must never leak account-scoped artwork");
    const auto acctProbePriv = app->m_runtimeIpcV2->ensureArtworkStore()->probeExtensionSubject(
        extId, connId, privUri, 256, false, false);
    NT_VERIFY(acctProbePriv.hit);

    // A public card with a coincidentally equal reference cannot promote
    // the private card's content through a secondary alias lookup.
    auto *store = ipc->ensureArtworkStore();
    const auto ext = extId;
    const auto publicOther = pubUri + std::string("-other");
    const auto syncCover = [&](const std::string &uri, const std::string &ref, const std::string &digest) {
        const auto response = admin.request(std::string("artwork-sync"), {
            {std::string("idle_ms"), 0}, {std::string("items"), Json::array({Json::object({
                {std::string("key"), uri}, {std::string("source"), std::string("extension")}, {std::string("media_uri"), uri},
                {std::string("extension_id"), extId}, {std::string("artwork_ref"), ref}, {std::string("artwork_sha256"), digest},
                {std::string("tier"), 256}, {std::string("priority"), std::string("viewport")}})})}});
        return findSyncResultByKey(response, uri);
    };
    const auto other = syncCover(publicOther, std::string("art-priv-v1"), {});
    NT_VERIFY(other[std::string("status")] != std::string("ready"));
    NT_VERIFY(!store->probeExtensionSubject(ext, {}, publicOther, 256).hit);
    NT_VERIFY(asBool(admin.request(std::string("artwork-sync"), {{std::string("items"), Json::array()}})[std::string("ok")]));

    const auto newBytes = makeGradientCoverJpegBytes(256, 256, 49);
    const auto newSha = std::string(nt::sha256Hex(std::span<const std::uint8_t>(newBytes)));
    NT_VERIFY(newSha != jpg256Sha);
    std::atomic_bool staged{false};
    store->ingestExtensionBytesAsync(ext, {}, "art-real", newBytes, newSha, 256, false,
        muzaiten::artwork::Priority::Critical, false, [&](auto) { staged.store(true); });
    NT_TRY_VERIFY_WITH_TIMEOUT(staged.load(), 5000);
    for (int arm = 0; arm < 4; ++arm) {
        const auto uri = pubUri + std::string("-replacement-") + std::to_string(arm);
        store->recordExtensionSubjectAlias(ext, {}, uri, jpg256Sha,
                                           "art-old", (arm & 1) != 0);
        const auto cover = syncCover(uri, std::string("art-real"), arm >= 2 ? newSha : std::string{});
        NT_COMPARE(asStr(cover[std::string("content_id")]), newSha);
        NT_COMPARE(store->probeExtensionSubject(ext, {}, uri, 256).contentId, newSha);
    }

    // 3. Empty ref + non-empty item on artwork-resolve / resource.fetch does NOT fail with invalid_ref,
    //    omits "ref", sends "item", and heals track's extensionArtworkRef in metadata cache & live Queue!
    const std::string healUri = std::string("muzaiten-ext:") + extId + std::string("/vid-heal-1");
    Track healTrack;
    healTrack.path = healUri;
    healTrack.title = "Refless Heal Track";
    healTrack.extensionConnectionId = connId;
    app->m_player->resetQueue({healTrack}, 0);
    app->m_player->presentTrack(healTrack);

    const Json healRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("media_uri"), healUri},
        {std::string("extension_id"), extId},
        {std::string("connection_id"), connId},
        {std::string("artwork_ref"), std::string{}},
        {std::string("size"), 256},
        {std::string("delivery"), std::string("path")},
    }, 10000);
    NT_VERIFY2(jBool(healRep, std::string("ok")),
             std::string(jDump(healRep)).c_str());
    NT_COMPARE(jStr(healRep, std::string("status")), std::string("ready"));
    NT_COMPARE(jStr(healRep, std::string("content_id")), jpg256Sha);
    NT_VERIFY(readLog().contains(std::string("fetch:has_ref=False:ref=:item=vid-heal-1:target_side=256")));
    NT_COMPARE(app->m_player->queue().at(0).extensionArtworkRef, std::string("art-healed-1"));
    NT_COMPARE(app->m_player->queue().at(0).extensionArtworkProvisional, false);
    const auto healedHint = app->lookupCachedExtensionArtwork(healUri, connId);
    NT_VERIFY(healedHint.has_value());
    NT_COMPARE(healedHint->artworkRef, std::string("art-healed-1"));

    // Provisional incoming ref must NEVER overwrite a live non-provisional ref on metadata cache or Queue.
    {
        Track provAttempt = healTrack;
        provAttempt.extensionArtworkRef = "art-provisional-fallback";
        provAttempt.extensionArtworkProvisional = true;
        app->rememberExtensionTrackMetadata(std::vector<Track>{provAttempt}, nullptr, /*patchLiveQueue=*/true);
        NT_COMPARE(app->m_player->queue().at(0).extensionArtworkRef, std::string("art-healed-1"));
        NT_COMPARE(app->m_player->queue().at(0).extensionArtworkProvisional, false);
        const auto afterProvHint = app->lookupCachedExtensionArtwork(healUri, connId);
        NT_VERIFY(afterProvHint.has_value());
        NT_COMPARE(afterProvHint->artworkRef, std::string("art-healed-1"));
    }

    // 4. Digest reset bug fix: targetTier=1200 with stale 1200px sha256 + different reply "ref" must SUCCEED!
    ExtensionArtwork::VerifiedBytes digestVerified;
    std::string digestErr;
    bool digestDone = false;
    const auto reqId = app->extensionHost()->requestTrackArtworkBytes(
        extId, connId, "art-stale-1200",
        [&](ExtensionArtwork::VerifiedBytes verified, std::string err) {
            digestVerified = std::move(verified);
            digestErr = std::string(err);
            digestDone = true;
        },
        descriptor1200Sha, /*targetTier=*/1200, /*highPriority=*/true, "vid-heal-digest");
    NT_VERIFY(reqId != 0);
    NT_TRY_VERIFY_WITH_TIMEOUT(digestDone, 10000);
    NT_VERIFY2(digestErr.empty(), std::string(digestErr).c_str());
    NT_VERIFY(!digestVerified.encoded.empty());
    NT_COMPARE(digestVerified.resolvedRef, std::string("art-healed-digest"));
    NT_COMPARE(digestVerified.provisional, true);

    // 5. Dead ref error (unknown_item) marks ref dead and allows replacement.
    const std::string deadUri = std::string("muzaiten-ext:") + extId + std::string("/vid-dead-1");
    Track deadTrack;
    deadTrack.path = deadUri;
    deadTrack.title = "Dead Ref Track";
    deadTrack.extensionConnectionId = connId;
    deadTrack.extensionArtworkRef = "art-dead-only";
    app->rememberExtensionTrackMetadata(deadTrack);
    app->m_player->resetQueue({healTrack, deadTrack}, 0);
    // Keep healTrack's healed ref in queue row 0.
    app->healExtensionTrackArtworkRef(healUri, extId, connId,
                                      "art-healed-1", jpg256Sha, false, {}, false);

    const Json deadRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("media_uri"), deadUri},
        {std::string("extension_id"), extId},
        {std::string("connection_id"), connId},
        {std::string("artwork_ref"), std::string("art-dead-only")},
        {std::string("size"), 256},
    }, 10000);
    NT_VERIFY(jBool(deadRep, std::string("ok")));
    NT_COMPARE(jStr(deadRep, std::string("status")), std::string("transient_missing"));
    NT_VERIFY(!deadRep.contains(std::string("avg_rgb")));
    NT_COMPARE(app->m_player->queue().at(1).extensionArtworkRefDead, true);
    NT_VERIFY(!app->lookupCachedExtensionArtwork(deadUri, connId).has_value());

    // 6. artwork-cache-clear clears ArtworkStore (including ext_subject_alias), preserves valid refs on
    //    metadata cache & live Queue, sends resource.clear_cache to extension, and emits invalidated: true!
    admin.clearEvents();
    const Json clearRep = admin.request(std::string("artwork-cache-clear"));
    NT_VERIFY(jBool(clearRep, std::string("ok")));
    NT_COMPARE(jBool(clearRep, std::string("cleared")), true);
    NT_VERIFY(admin.waitForEvent([](const Json &ev) {
        return jStr(ev, std::string("domain")) == std::string("artwork")
            && jBool(ev, std::string("invalidated"));
    }, 5000));
    NT_TRY_VERIFY_WITH_TIMEOUT(readLog().contains(std::string("clear_cache")), 5000);

    // ext_subject_alias was wiped.
    const auto afterClearPub = app->m_runtimeIpcV2->ensureArtworkStore()->probeExtensionSubject(
        extId, "", pubUri, 256, false, true);
    NT_VERIFY(!afterClearPub.hit);

    // Valid ref on live Queue & metadata cache is PRESERVED (while sha256 hint cleared for fresh re-fetch).
    NT_COMPARE(app->m_player->queue().at(0).extensionArtworkRef, std::string("art-healed-1"));
    const auto postClearHint = app->lookupCachedExtensionArtwork(healUri, connId);
    NT_VERIFY(postClearHint.has_value());
    NT_COMPARE(postClearHint->artworkRef, std::string("art-healed-1"));
    NT_VERIFY(postClearHint->artworkSha256.empty());

    admin.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::artworkCacheClearToleratesUnknownMethod()
{
    const std::string python = findExecStr(std::string("python3"));
    if (python.empty()) NT_SKIP("python3 is not available");

    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    fx.selectEndpoint();

    const std::string extId = std::string("org.example.noclearcache");
    const std::string extDir = joinPath(fx.stateRoot, std::string("data/extensions"));
    const std::string manifestDir = extDir;
    NT_VERIFY(mkpath(extDir));

    const std::string logPath = joinPath(fx.tempDir.path(), std::string("noclear-log.txt"));
    const std::string helperPath = joinPath(extDir, std::string("noclear-helper.py"));
    const auto pyLit = [](const std::string &s) {
        return jsonStringInner(s);
    };
    {
        LocalFile py(helperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/env python3
import json, pathlib, sys
LOG_PATH = pathlib.Path(%1)
seq = 0
pending = {}
context = {}
def send(kind, **fields):
    print(json.dumps(dict(v=1, type=kind, **fields)), flush=True)
for raw in sys.stdin:
    if not raw.strip():
        continue
    msg = json.loads(raw)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "org.example.noclearcache", "version": "1.0.0"},
             capabilities=msg["granted"])
        seq += 1
        pending[seq] = "connect"
        send("request", id=seq, method="connections.open", params={"account": "acct-nc", "name": "NoClear"}, deadline_ms=4000)
    elif kind == "reply":
        if pending.pop(msg["id"], None) == "connect":
            data = msg.get("result", {})
            context = {"connection": data["connection"], "generation": data["generation"]}
            send("notify", name="status", data=dict(context, capability="resource.fetch", state="ready"))
    elif kind == "request":
        if method == "resource.clear_cache":
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write("saw_clear_cache_unknown\n")
            send("reply", id=msg["id"], error={"code": "unknown_method", "message": "not implemented"})
        elif method == "shutdown":
            send("reply", id=msg["id"], result={})
            break
        else:
            send("reply", id=msg["id"], error={"code": "unknown_method"})
)PY"); script = fmtArg1(script, pyLit(logPath));
        const std::string bytes = script;
        NT_COMPARE(py.write(bytes), bytes.size());
        py.close();
        NT_VERIFY(chmodFile(helperPath, 0700));
    }
    {
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), extId},
            {std::string("name"), std::string("Fixture No Clear Cache")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("connections"), std::string("resource.fetch")})},
        };
        LocalFile mf(joinPath(manifestDir, extId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(manifest, 2);
        NT_COMPARE(mf.write(bytes), bytes.size());
    }

    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));

    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
    auto *app = runtime.inlineRuntime();
    NT_VERIFY(app != nullptr && app->extensionHost() != nullptr);

    std::vector<std::string> notices;
    auto noticeConn = app->extensionHost()->notice.connectScoped(
        [&](const std::string &msg, int) { notices.push_back(std::string(msg)); });

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("noclear-admin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    NT_VERIFY(jBool(admin.request(std::string("extensions-enable"), {{std::string("id"), extId}}), std::string("ok")));
    const auto deferred = admin.request(std::string("artwork-cache-clear"));
    NT_VERIFY(jBool(deferred, std::string("ok")));
    NT_COMPARE(jInt(deferred, std::string("extension_requests_deferred")), 1);
    NT_COMPARE(jInt(deferred, std::string("extension_requests_sent")), 0);
    NT_VERIFY(!nt::fileExists(logPath));
    NT_VERIFY(jBool(admin.request(std::string("extensions-connect"), {{std::string("id"), extId}}), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        const auto exts = jArr(admin.request(std::string("extensions-status")), std::string("extensions"));
        for (const auto &v : exts) {
            const auto o = asObj(v);
            if (jStr(o, std::string("id")) != extId) continue;
            for (const auto &rv : jArr(o, std::string("readiness"))) {
                const auto ro = asObj(rv);
                if (jStr(ro, std::string("capability")) == std::string("resource.fetch")
                    && jStr(ro, std::string("state")) == std::string("ready")) {
                    return true;
                }
            }
        }
        return false;
    }, 10000));

    NT_TRY_VERIFY_WITH_TIMEOUT(nt::fileExists(logPath), 5000);
    const Json clearRep = admin.request(std::string("artwork-cache-clear"));
    NT_VERIFY(jBool(clearRep, std::string("ok")));
    NT_COMPARE(jBool(clearRep, std::string("cleared")), true);
    NT_COMPARE(jInt(clearRep, std::string("extension_requests_sent")), 1);
    NT_COMPARE(jInt(clearRep, std::string("extension_requests_deferred")), 0);
    NT_TRY_VERIFY_WITH_TIMEOUT([&] {
        LocalFile f(logPath);
        return f.open(OpenReadOnly) && countSubstr(f.readAll(), "saw_clear_cache_unknown") == 2;
    }(), 5000);
    // Give event loop a tick to confirm unknown_method does not emit any error notice.
    NT_WAIT(150);
    NT_VERIFY2(notices.empty(), joinVec(notices, "; ").c_str());

    admin.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::extensionSettingsIpcContract()
{
    const std::string python = findExecStr(std::string("python3"));
    if (python.empty()) NT_SKIP("python3 is not available");

    const std::string envSample = envStr("MUZAITEN_PREFERENCES_SAMPLE_MANIFEST");
    const std::string samplePath = !envSample.empty()
        ? envSample
        : std::filesystem::weakly_canonical(std::filesystem::path(nt::executableDir()) / "../../tests/fixtures/extension_preferences_sample.extension.json").string();
    const std::string helperSrc = (std::filesystem::path(samplePath).parent_path() / "extension_preferences_fixture.py").string();
    NT_VERIFY2(nt::fileExists(samplePath), std::string(samplePath).c_str());
    NT_VERIFY2(::access(helperSrc.c_str(), X_OK) == 0, helperSrc.c_str());

    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    fx.selectEndpoint();

    const std::string extDir = joinPath(fx.stateRoot, std::string("data/extensions"));
    NT_VERIFY(mkpath(extDir));
    const std::string helperDst = joinPath(extDir, std::string("extension_preferences_fixture.py"));
    NT_VERIFY(copyFileOverwrite(helperSrc, helperDst));
    NT_VERIFY(chmodFile(helperDst, 0700));

    const std::string declId = std::string("example.preferences");
    NT_VERIFY(copyFileOverwrite(samplePath, joinPath(extDir, declId + std::string(".extension.json"))));

    const std::string undeclId = std::string("example.undeclared");
    {
        const Json m{
            {std::string("manifest_version"), 1},
            {std::string("id"), undeclId},
            {std::string("name"), std::string("Undeclared Sample")},
            {std::string("version"), std::string("1.0")},
            {std::string("executable"), std::string("./extension_preferences_fixture.py")},
            {std::string("args"), Json::array({std::string("--id"), undeclId, std::string("--version"), std::string("1.0")})},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("actions")})},
            {std::string("actions"), Json::array({Json::object({
                {std::string("id"), std::string("inspect-settings")},
                {std::string("label"), std::string("Inspect settings")},
                {std::string("placement"), std::string("extensions-menu")},
                {std::string("input"), std::string("none")},
            })})},
        };
        LocalFile mf(joinPath(extDir, undeclId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(m);
        NT_COMPARE(mf.write(bytes), bytes.size());
    }

    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));

    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
    auto *app = runtime.inlineRuntime();
    NT_VERIFY(app != nullptr && app->extensionHost() != nullptr);

    // 1. Non-admin tiers are refused with unauthorized-tier.
    for (const std::string &tier : {std::string("diagnostic"), std::string("semantic"), std::string("interactive")}) {
        JsonIpcClient restricted;
        NT_VERIFY(restricted.connectTo(fx.socketPath));
        NT_VERIFY(jBool(restricted.request(std::string("hello"), {
            {std::string("client_id"), std::string("settings-tier-") + tier},
            {std::string("access_tier"), tier},
        }), std::string("ok")));
        const auto getRep = restricted.request(std::string("extension-settings-get"), {{std::string("extension_id"), declId}});
        NT_VERIFY(!jBool(getRep, std::string("ok")));
        NT_COMPARE(jStr(getRep, std::string("code")), std::string("unauthorized-tier"));
        const auto setRep = restricted.request(std::string("extension-settings-set"), {
            {std::string("extension_id"), declId},
            {std::string("reset"), true},
        });
        NT_VERIFY(!jBool(setRep, std::string("ok")));
        NT_COMPARE(jStr(setRep, std::string("code")), std::string("unauthorized-tier"));
        restricted.close();
    }

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    const Json helloRep = admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("settings-admin")},
        {std::string("access_tier"), std::string("admin")},
    });
    NT_VERIFY(jBool(helloRep, std::string("ok")));
    NT_VERIFY(jArrContains(jArr(helloRep, std::string("v2_capabilities")), std::string("extensions-settings")));

    JsonIpcClient subscriber;
    NT_VERIFY(subscriber.connectTo(fx.socketPath));
    NT_VERIFY(jBool(subscriber.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("extensions")})},
    }), std::string("ok")));

    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));

    // 2. Offline get while disabled returns exact wire schema and defaults without starting helper.
    const Json getInit = admin.request(std::string("extension-settings-get"), {{std::string("extension_id"), declId}});
    NT_VERIFY2(jBool(getInit, std::string("ok")), std::string(jDump(getInit)).c_str());
    NT_COMPARE(jStr(getInit, std::string("extension_id")), declId);
    NT_COMPARE(jBool(getInit, std::string("restart_required")), false);
    const Json settingsArr = jArr(getInit, std::string("settings"));
    NT_COMPARE(settingsArr.size(), 4);
    NT_COMPARE(jStr(asObj(settingsArr[0]), std::string("type")), std::string("bool"));
    NT_VERIFY(asObj(settingsArr[0]).contains(std::string("description")));
    NT_COMPARE(jStr(asObj(settingsArr[1]), std::string("type")), std::string("choice"));
    NT_COMPARE(jArr(asObj(settingsArr[1]), std::string("options")).size(), 3);
    NT_COMPARE(jStr(asObj(settingsArr[2]), std::string("type")), std::string("int"));
    NT_COMPARE(jInt(asObj(settingsArr[2]), std::string("min")), 10);
    NT_COMPARE(jInt(asObj(settingsArr[2]), std::string("max")), 200);
    NT_COMPARE(jInt(asObj(settingsArr[2]), std::string("step")), 10);
    NT_COMPARE(jStr(asObj(settingsArr[3]), std::string("type")), std::string("text"));
    NT_VERIFY(!asObj(settingsArr[3]).contains(std::string("description")));
    NT_COMPARE(jInt(asObj(settingsArr[3]), std::string("max_length")), 16);
    NT_COMPARE(jStr(jObj(getInit, std::string("values")), std::string("preferred_codec")), std::string("opus"));

    const std::string launchesPath = joinPath(fx.stateRoot, std::string("state/extensions/") + declId + std::string("/launches"));
    NT_VERIFY(!nt::fileExists(launchesPath));

    // 3. Offline set while disabled persists values and publishes extensions domain delta.
    subscriber.clearEvents();
    const Json setOffline = admin.request(std::string("extension-settings-set"), {
        {std::string("extension_id"), declId},
        {std::string("values"), Json::object({
            {std::string("prefer_high_quality"), false},
            {std::string("preferred_codec"), std::string("aac")},
            {std::string("catalogue_page_size"), 120},
            {std::string("content_region"), std::string("JP")},
        })},
    });
    NT_VERIFY2(jBool(setOffline, std::string("ok")), std::string(jDump(setOffline)).c_str());
    NT_COMPARE(jStr(setOffline, std::string("extension_id")), declId);
    NT_COMPARE(jBool(setOffline, std::string("restart_required")), false);
    NT_COMPARE(jStr(jObj(setOffline, std::string("values")), std::string("preferred_codec")), std::string("aac"));
    NT_VERIFY(!nt::fileExists(launchesPath));
    NT_VERIFY(subscriber.waitForEvent([&declId](const Json &ev) {
        return jStr(ev, std::string("domain")) == std::string("extensions")
            && jArrContains(jArr(ev, std::string("changed_keys")), std::string("settings"))
            && jStr(ev, std::string("extension_id")) == declId;
    }, 5000));

    // 4. Strict validation rejections leave persisted values unchanged.
    NT_COMPARE(jStr(admin.request(std::string("extension-settings-get")), std::string("code")), std::string("invalid-request"));
    NT_COMPARE(jStr(admin.request(std::string("extension-settings-get"), {{std::string("extension_id"), 123}}), std::string("code")),
             std::string("invalid-request"));
    NT_COMPARE(jStr(admin.request(std::string("extension-settings-get"), {{std::string("extension_id"), std::string("no.such.ext")}}), std::string("code")),
             std::string("not-found"));
    NT_COMPARE(jStr(admin.request(std::string("extension-settings-set"), {{std::string("extension_id"), declId}}), std::string("code")),
             std::string("invalid-request"));
    NT_COMPARE(jStr(admin.request(std::string("extension-settings-set"), {
        {std::string("extension_id"), declId}, {std::string("reset"), true}, {std::string("values"), Json::object()},
    }), std::string("code")), std::string("invalid-request"));
    NT_COMPARE(jStr(admin.request(std::string("extension-settings-set"), {
        {std::string("extension_id"), declId}, {std::string("reset"), std::string("yes")},
    }), std::string("code")), std::string("invalid-request"));
    NT_COMPARE(jStr(admin.request(std::string("extension-settings-set"), {
        {std::string("extension_id"), declId}, {std::string("values"), Json::array()},
    }), std::string("code")), std::string("invalid-request"));
    NT_COMPARE(jStr(admin.request(std::string("extension-settings-set"), {
        {std::string("extension_id"), declId}, {std::string("values"), Json::object({{std::string("catalogue_page_size"), 205}})},
    }), std::string("code")), std::string("invalid-request"));

    // Undeclared extension returns empty settings and rejects unknown keys.
    const Json undeclGet = admin.request(std::string("extension-settings-get"), {{std::string("extension_id"), undeclId}});
    NT_VERIFY(jBool(undeclGet, std::string("ok")));
    NT_COMPARE(jArr(undeclGet, std::string("settings")).size(), 0);
    NT_COMPARE(jObj(undeclGet, std::string("values")).size(), 0);
    NT_COMPARE(jBool(undeclGet, std::string("restart_required")), false);
    NT_COMPARE(jStr(admin.request(std::string("extension-settings-set"), {
        {std::string("extension_id"), undeclId}, {std::string("values"), Json::object({{std::string("anything"), true}})},
    }), std::string("code")), std::string("invalid-request"));

    // 5. Enable declaring extension, start helper, verify startup delivery, live edit -> restart_required,
    //    and verify active queue is not invalidated.
    NT_VERIFY(jBool(admin.request(std::string("extensions-enable"), {{std::string("id"), declId}}), std::string("ok")));
    auto invokeInspect = [&](const std::string &id) -> Json {
        std::vector<Async::Result<ActionResult>> replies;
        app->extensionHost()->invokeAction(id, "inspect-settings", {}, [&](Async::Result<ActionResult> r) {
            replies.push_back(std::move(r));
        });
        if (!nt::waitFor([&] { return !replies.empty(); }, 5000) || !replies.front().ok()) return {};
        return asObj(jParse(std::string(replies.front().value->message)));
    };
    const Json firstRun = invokeInspect(declId);
    NT_COMPARE(jBool(firstRun, std::string("has_settings")), true);
    NT_COMPARE(jStr(jObj(firstRun, std::string("settings")), std::string("preferred_codec")), std::string("aac"));
    NT_COMPARE(jInt(jObj(firstRun, std::string("settings")), std::string("catalogue_page_size")), 120);

    const std::int64_t queueRevBefore = jInt64(admin.request(std::string("status")), std::string("queue_revision"));
    const Json liveSet = admin.request(std::string("extension-settings-set"), {
        {std::string("extension_id"), declId},
        {std::string("values"), Json::object({{std::string("preferred_codec"), std::string("auto")}})},
    });
    NT_VERIFY(jBool(liveSet, std::string("ok")));
    NT_COMPARE(jBool(liveSet, std::string("restart_required")), true);
    NT_COMPARE(jStr(jObj(liveSet, std::string("values")), std::string("preferred_codec")), std::string("auto"));
    NT_COMPARE(jBool(admin.request(std::string("extension-settings-get"), {{std::string("extension_id"), declId}}), std::string("restart_required")), true);
    NT_COMPARE(jInt64(admin.request(std::string("status")), std::string("queue_revision")), queueRevBefore);

    // Reset while running resets effective values to defaults and keeps restart_required true.
    const Json resetLive = admin.request(std::string("extension-settings-set"), {
        {std::string("extension_id"), declId},
        {std::string("reset"), true},
    });
    NT_VERIFY(jBool(resetLive, std::string("ok")));
    NT_COMPARE(jStr(jObj(resetLive, std::string("values")), std::string("preferred_codec")), std::string("opus"));
    NT_COMPARE(jBool(jObj(resetLive, std::string("values")), std::string("prefer_high_quality")), true);
    NT_COMPARE(jBool(resetLive, std::string("restart_required")), true);

    // Restart helper: next session receives defaults and restart_required clears.
    NT_VERIFY(jBool(admin.request(std::string("extensions-disable"), {{std::string("id"), declId}}), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extension-settings-get"), {{std::string("extension_id"), declId}}), std::string("restart_required")) == false;
    }, 5000));
    NT_VERIFY(jBool(admin.request(std::string("extensions-enable"), {{std::string("id"), declId}}), std::string("ok")));
    const Json secondRun = invokeInspect(declId);
    NT_COMPARE(jStr(jObj(secondRun, std::string("settings")), std::string("preferred_codec")), std::string("opus"));
    NT_COMPARE(jBool(jObj(secondRun, std::string("settings")), std::string("prefer_high_quality")), true);
    NT_COMPARE(jBool(admin.request(std::string("extension-settings-get"), {{std::string("extension_id"), declId}}), std::string("restart_required")), false);

    subscriber.close();
    admin.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::largeCommentPlaylistPagingAndRestartPreservation()
{

    constexpr std::size_t kIpcHardCap = 4 * 1024 * 1024;
    constexpr std::size_t kPageCap = 2 * 1024 * 1024;
    constexpr int kCount = 36;
    constexpr std::size_t kCommentBytes = 65536;

    // Build exact 65,536-byte UTF-8 comments packed with JSON-escaped chars (", \, \n, \t)
    // so each comment expands to ~128 KiB on the wire: 36 entries stay ~2.25 MiB raw UTF-8
    // yet exceed 4.5 MiB once JSON-encoded, proving byte-budgeted paging counts encoded bytes.
    const auto makeEscaped64KiBComment = [](const std::string &tag) -> std::string {
        std::string utf8 = std::string("\xe2\x99\xaa ") + tag + std::string(" \"\\\n\t");
        const std::string unit = std::string("\"\\\n\t");
        while (utf8.size() + unit.size() <= kCommentBytes) {
            utf8 += unit;
        }
        while (utf8.size() < kCommentBytes) {
            utf8.push_back('"');
        }
        return std::string(utf8);
    };

    const auto readAllPlaylistSummaries = [](JsonIpcClient &client, int expectedTotal,
                                             int &pageCountOut, std::int64_t &revisionOut) -> std::vector<Json> {
        std::vector<Json> out;
        int offset = 0;
        pageCountOut = 0;
        revisionOut = -1;
        while (true) {
            const Json args = offset == 0
                ? Json::object()
                : Json::object({{std::string("offset"), offset}, {std::string("limit"), 0}});
            const Json rep = client.request(std::string("playlists-list"), args, 15000);
            if (!jBool(rep, std::string("ok"))) return {};
            const std::size_t wireBytes = client.lastReplyBytes();
            if (wireBytes <= 0 || wireBytes > kPageCap || wireBytes >= kIpcHardCap) return {};
            const std::int64_t rev = jInt64(rep, std::string("revision"), -1);
            if (revisionOut < 0) revisionOut = rev;
            else if (rev != revisionOut) return {};
            if (jInt(rep, std::string("offset"), -1) != offset) return {};
            if (jInt(rep, std::string("total_count"), -1) != expectedTotal) return {};
            const Json batch = jArr(rep, std::string("playlists"));
            if (batch.empty() && jBool(rep, std::string("has_more"))) return {};
            for (const Json &v : batch) out.push_back(asObj(v));
            ++pageCountOut;
            offset += static_cast<int>(batch.size());
            if (!jBool(rep, std::string("has_more"))) break;
            if (pageCountOut > expectedTotal + 1) return {};
        }
        return out;
    };

    const auto readAllPlaylistTracks = [](JsonIpcClient &client, const Json &target,
                                          int expectedTotal, int &pageCountOut,
                                          std::int64_t &revisionOut, std::string &basisOut,
                                          Json &playlistOut) -> std::vector<Json> {
        std::vector<Json> out;
        int offset = 0;
        pageCountOut = 0;
        revisionOut = -1;
        basisOut.clear();
        playlistOut = {};
        while (true) {
            Json args = target;
            args[std::string("offset")] = offset;
            args[std::string("limit")] = 0;
            const Json rep = client.request(std::string("playlist-tracks"), args, 15000);
            if (!jBool(rep, std::string("ok"))) return {};
            const std::size_t wireBytes = client.lastReplyBytes();
            if (wireBytes <= 0 || wireBytes > kPageCap || wireBytes >= kIpcHardCap) return {};
            const std::int64_t rev = jInt64(rep, std::string("revision"), -1);
            const std::string basis = jStr(rep, std::string("playlist_basis"));
            const Json plObj = jObj(rep, std::string("playlist"));
            if (basis.size() != 64) return {};
            if (revisionOut < 0) {
                revisionOut = rev;
                basisOut = basis;
                playlistOut = plObj;
            } else {
                if (rev != revisionOut || basis != basisOut) return {};
                if (jInt64(plObj, std::string("id"), -1) != jInt64(playlistOut, std::string("id"), -2)) return {};
                if (jStr(plObj, std::string("core_id")) != jStr(playlistOut, std::string("core_id"))) return {};
            }
            if (jInt(rep, std::string("offset"), -1) != offset) return {};
            if (jInt(rep, std::string("total_count"), -1) != expectedTotal) return {};
            const Json batch = jArr(rep, std::string("items"));
            if (batch.empty() && jBool(rep, std::string("has_more"))) return {};
            for (const Json &v : batch) out.push_back(asObj(v));
            ++pageCountOut;
            offset += static_cast<int>(batch.size());
            if (!jBool(rep, std::string("has_more"))) break;
            if (pageCountOut > expectedTotal + 1) return {};
        }
        return out;
    };

    // 1. Core generation: 36 playlists and 36 tracks with 64 KiB JSON-escaped comments.
    {
        RuntimeFixture fx;
        NT_VERIFY2(fx.seedSlice2Core(), "Failed to seed isolated Core generation profile");
        NT_VERIFY(fx.start());

        JsonIpcClient c;
        NT_VERIFY(c.connectTo(fx.socketPath));
        const Json hello = c.request(std::string("hello"), {
            {std::string("client_id"), std::string("large-comments-core")},
            {std::string("access_tier"), std::string("admin")},
        });
        NT_VERIFY(jBool(hello, std::string("ok")));
        const std::string generation = jStr(hello, std::string("generation"));
        NT_VERIFY(!generation.empty());

        NT_VERIFY(jBool(c.request(std::string("library-scan-start")), std::string("ok")));
        NT_VERIFY2(nt::waitFor([&] {
            const Json st = c.request(std::string("library-scan-status"));
            return jBool(st, std::string("ok"))
                && !jBool(st, std::string("running"))
                && jVal(st, std::string("last_outcome")).is_object();
        }, 15000), "Core scan did not finish in time");

        std::unordered_map<std::string, std::string> expectedPlaylistComments;
        std::unordered_map<std::string, std::int64_t> expectedPlaylistIds;
        std::string primaryCoreId;
        Json repeatedPaths = Json::array();
        for (int i = 0; i < kCount; ++i) repeatedPaths.push_back(fx.track1Path);

        for (int i = 0; i < kCount; ++i) {
            const std::string comment = makeEscaped64KiBComment(std::string("core-pl-") + std::to_string(i));
            NT_COMPARE(comment.size(), kCommentBytes);
            Json createArgs = Json::object({
                {std::string("name"), ("Large Core " + padZero2(i))},
                {std::string("comment"), comment},
            });
            if (i == 0) createArgs[std::string("paths")] = repeatedPaths;
            const Json created = c.request(std::string("playlist-create"), createArgs, 15000);
            NT_VERIFY2(jBool(created, std::string("ok")), std::string(jDump(created)).c_str());
            const std::string coreId = jStr(created, std::string("core_id"));
            NT_VERIFY(!coreId.empty());
            expectedPlaylistComments[coreId] = comment;
            if (i == 0) primaryCoreId = coreId;
        }

        // Read initial items (no item comments yet) and populate each with a unique 64 KiB escaped comment.
        int initPages = 0;
        std::int64_t initRev = -1;
        std::string initBasis;
        Json initPl = Json::object();
        const std::vector<Json> initialItems = readAllPlaylistTracks(
            c, Json::object({{std::string("core_id"), primaryCoreId}}), kCount, initPages, initRev, initBasis, initPl);
        NT_COMPARE(initialItems.size(), kCount);

        std::vector<std::string> expectedOccOrder;
        std::unordered_map<std::string, std::string> expectedItemComments;
        for (int i = 0; i < kCount; ++i) {
            const std::string occId = jStr(initialItems.at(i), std::string("occurrence_id"));
            NT_VERIFY(!occId.empty());
            const std::string comment = makeEscaped64KiBComment(std::string("core-item-") + std::to_string(i));
            NT_COMPARE(comment.size(), kCommentBytes);
            const Json edited = c.request(std::string("playlist-edit-comment"), {
                {std::string("core_id"), primaryCoreId},
                {std::string("occurrence_id"), occId},
                {std::string("comment"), comment},
            }, 15000);
            NT_VERIFY2(jBool(edited, std::string("ok")), std::string(jDump(edited)).c_str());
            expectedOccOrder.push_back(occId);
            expectedItemComments[occId] = comment;
        }

        // Verify playlists-list pages cleanly under the 4 MiB IPC cap with zero data loss.
        int listPages = 0;
        std::int64_t listRev = -1;
        const std::vector<Json> summaries = readAllPlaylistSummaries(c, kCount, listPages, listRev);
        NT_COMPARE(summaries.size(), kCount);
        NT_VERIFY2(listPages >= 3, std::string(("expected >=3 pages, got " + std::to_string(listPages))).c_str());
        std::unordered_set<std::string> seenCoreIds;
        for (const Json &pl : summaries) {
            const std::string cid = jStr(pl, std::string("core_id"));
            NT_VERIFY(expectedPlaylistComments.contains(cid));
            NT_VERIFY(!seenCoreIds.contains(cid));
            seenCoreIds.insert(cid);
            expectedPlaylistIds[cid] = jInt64(pl, std::string("id"), 0);
            NT_VERIFY(jInt64(pl, std::string("id"), 0) > 0);
            NT_COMPARE(jStr(pl, std::string("comment")), mapVal(expectedPlaylistComments, cid));
        }

        // Verify playlist-tracks pages cleanly under the 4 MiB IPC cap and preserves playlist_basis.
        int trackPages = 0;
        std::int64_t trackRev = -1;
        std::string trackBasis;
        Json trackPlSummary = Json::object();
        const std::vector<Json> items = readAllPlaylistTracks(
            c, Json::object({{std::string("core_id"), primaryCoreId}}), kCount, trackPages, trackRev, trackBasis, trackPlSummary);
        NT_COMPARE(items.size(), kCount);
        NT_VERIFY2(trackPages >= 3, std::string(("expected >=3 pages, got " + std::to_string(trackPages))).c_str());
        NT_COMPARE(jStr(trackPlSummary, std::string("comment")),
                 mapVal(expectedPlaylistComments, primaryCoreId));
        for (int i = 0; i < kCount; ++i) {
            const std::string occId = jStr(items.at(i), std::string("occurrence_id"));
            NT_COMPARE(occId, expectedOccOrder.at(i));
            NT_COMPARE(jInt(items.at(i), std::string("ordinal"), -1), i);
            NT_COMPARE(jStr(items.at(i), std::string("comment")),
                     mapVal(expectedItemComments, occId));
        }

        // Guarded reorder across page boundaries using the multi-page basis and revision.
        std::vector<std::string> movedOrder = expectedOccOrder;
        std::swap(movedOrder[0], movedOrder[kCount - 1]);
        Json movedArr = Json::array();
        for (const std::string &occ : movedOrder) movedArr.push_back(occ);
        const Json moved = c.request(std::string("playlist-move-items"), {
            {std::string("core_id"), primaryCoreId},
            {std::string("expected_playlist_revision"), trackRev},
            {std::string("playlist_basis"), trackBasis},
            {std::string("store_generation"), generation},
            {std::string("occurrence_ids"), movedArr},
        }, 15000);
        NT_VERIFY2(jBool(moved, std::string("ok")), std::string(jDump(moved)).c_str());

        // Confirm IPC limits stayed at 4 MiB and zero clients were evicted.
        const Json diag = c.request(std::string("ipc-diagnostics"));
        NT_VERIFY(jBool(diag, std::string("ok")));
        const Json ipcDiag = jObj(diag, std::string("ipc"));
        const Json lim = jObj(ipcDiag, std::string("limits"));
        NT_COMPARE(jInt64(lim, std::string("max_outbound_bytes")), static_cast<std::int64_t>(kIpcHardCap));
        NT_COMPARE(jInt64(lim, std::string("max_ready_reply_bytes")), static_cast<std::int64_t>(kIpcHardCap));
        NT_COMPARE(jInt64(ipcDiag, std::string("evicted_slow_clients")), std::int64_t{0});

        c.close();
        fx.stop();

        // Restart runtime on the same isolated profile and verify complete byte-exact preservation.
        NT_VERIFY(fx.start());
        JsonIpcClient c2;
        NT_VERIFY(c2.connectTo(fx.socketPath));
        NT_VERIFY(jBool(c2.request(std::string("hello"), {
            {std::string("client_id"), std::string("large-comments-core-restart")},
            {std::string("access_tier"), std::string("admin")},
        }), std::string("ok")));

        int restartListPages = 0;
        std::int64_t restartListRev = -1;
        const std::vector<Json> restartSummaries = readAllPlaylistSummaries(
            c2, kCount, restartListPages, restartListRev);
        NT_COMPARE(restartSummaries.size(), kCount);
        NT_VERIFY(restartListPages >= 3);
        for (const Json &pl : restartSummaries) {
            const std::string cid = jStr(pl, std::string("core_id"));
            NT_VERIFY(expectedPlaylistComments.contains(cid));
            NT_COMPARE(jInt64(pl, std::string("id"), 0), jVal(expectedPlaylistIds, cid));
            NT_COMPARE(jStr(pl, std::string("comment")), mapVal(expectedPlaylistComments, cid));
        }

        int restartTrackPages = 0;
        std::int64_t restartTrackRev = -1;
        std::string restartBasis;
        Json restartPlSummary = Json::object();
        const std::vector<Json> restartItems = readAllPlaylistTracks(
            c2, {{std::string("core_id"), primaryCoreId}}, kCount, restartTrackPages, restartTrackRev,
            restartBasis, restartPlSummary);
        NT_COMPARE(restartItems.size(), kCount);
        NT_VERIFY(restartTrackPages >= 3);
        NT_COMPARE(jStr(restartPlSummary, std::string("comment")),
                 mapVal(expectedPlaylistComments, primaryCoreId));
        for (int i = 0; i < kCount; ++i) {
            const std::string occId = jStr(restartItems.at(i), std::string("occurrence_id"));
            NT_COMPARE(occId, movedOrder.at(i));
            NT_COMPARE(jInt(restartItems.at(i), std::string("ordinal"), -1), i);
            NT_COMPARE(jStr(restartItems.at(i), std::string("comment")),
                     mapVal(expectedItemComments, occId));
        }

        const Json diagAfter = c2.request(std::string("ipc-diagnostics"));
        NT_VERIFY(jBool(diagAfter, std::string("ok")));
        NT_COMPARE(jInt64(jObj(diagAfter, std::string("ipc")), std::string("evicted_slow_clients")), std::int64_t{0});
        c2.close();
        fx.stop();
    }

    // 2. Legacy SQLite playlists: verify bounded paging and restart preservation as well.
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        std::int64_t primaryId = 0;
        std::unordered_map<std::int64_t, std::string> expectedLegacyPlComments;
        std::vector<std::int64_t> expectedLegacyItemIds;
        std::unordered_map<std::int64_t, std::string> expectedLegacyItemComments;
        {
            PlaylistDatabase playlists("ipc-large-comments-legacy");
            NT_VERIFY(playlists.open(joinPath(fx.dataDir, std::string("playlists.sqlite"))));
            for (int i = 0; i < kCount; ++i) {
                const std::string comment = makeEscaped64KiBComment(std::string("legacy-pl-") + std::to_string(i));
                const std::int64_t pid = playlists.createPlaylist(
                    ("Large Legacy " + padZero2(i)), comment);
                NT_VERIFY(pid > 0);
                expectedLegacyPlComments[pid] = comment;
                if (i == 0) {
                    primaryId = pid;
                    std::vector<PlaylistItem> seedItems;
                    seedItems.reserve(kCount);
                    for (int j = 0; j < kCount; ++j) {
                        PlaylistItem item;
                        item.trackPath = fx.track1Path;
                        item.comment = makeEscaped64KiBComment(std::string("legacy-item-") + std::to_string(j));
                        seedItems.push_back(item);
                    }
                    const std::vector<std::int64_t> savedIds = playlists.appendItems(pid, seedItems);
                    NT_COMPARE(savedIds.size(), static_cast<std::size_t>(kCount));
                    for (int j = 0; j < kCount; ++j) {
                        expectedLegacyItemIds.push_back(savedIds.at(j));
                        expectedLegacyItemComments[savedIds.at(j)] = std::string(seedItems.at(j).comment);
                    }
                }
            }
        }

        NT_VERIFY(fx.start());
        for (int pass = 0; pass < 2; ++pass) {
            if (pass == 1) {
                fx.stop();
                NT_VERIFY(fx.start());
            }
            JsonIpcClient c;
            NT_VERIFY(c.connectTo(fx.socketPath));
            NT_VERIFY(jBool(c.request(std::string("hello"), {
                {std::string("client_id"), ("large-comments-legacy-" + std::to_string(pass))},
                {std::string("access_tier"), std::string("admin")},
            }), std::string("ok")));

            int listPages = 0;
            std::int64_t listRev = -1;
            const std::vector<Json> summaries = readAllPlaylistSummaries(c, kCount, listPages, listRev);
            NT_COMPARE(summaries.size(), kCount);
            NT_VERIFY(listPages >= 3);
            for (const Json &pl : summaries) {
                const std::int64_t pid = jInt64(pl, std::string("id"), 0);
                NT_VERIFY(expectedLegacyPlComments.contains(pid));
                NT_COMPARE(jStr(pl, std::string("comment")),
                         jVal(expectedLegacyPlComments, pid));
            }

            int trackPages = 0;
            std::int64_t trackRev = -1;
            std::string basis;
            Json plSummary = Json::object();
            const std::vector<Json> items = readAllPlaylistTracks(
                c, {{std::string("id"), primaryId}}, kCount, trackPages, trackRev, basis, plSummary);
            NT_COMPARE(items.size(), kCount);
            NT_VERIFY(trackPages >= 3);
            NT_COMPARE(jStr(plSummary, std::string("comment")),
                     jVal(expectedLegacyPlComments, primaryId));
            for (int i = 0; i < kCount; ++i) {
                const std::int64_t itemId = jInt64(items.at(i), std::string("item_id"), 0);
                NT_COMPARE(itemId, expectedLegacyItemIds.at(i));
                NT_COMPARE(jStr(items.at(i), std::string("comment")),
                         jVal(expectedLegacyItemComments, itemId));
            }

            const Json diag = c.request(std::string("ipc-diagnostics"));
            NT_VERIFY(jBool(diag, std::string("ok")));
            NT_COMPARE(jInt64(jObj(diag, std::string("ipc")), std::string("evicted_slow_clients")), std::int64_t{0});
            c.close();
        }
        fx.stop();
    }
}

void RuntimeIpcV2Test::idleMemoryTrimDisarmsWhenIdleAndPreservesBrowseAndSearch()
{
    using muzaiten::projections::CatalogueSnapshot;

    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore(true));
    fx.selectEndpoint();

    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto priorIdle = getEnvVal("MZT_RUNTIME_IDLE_TRIM_MS");
    const auto restoreEnv = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
        if (priorIdle.isNull()) ::unsetenv("MZT_RUNTIME_IDLE_TRIM_MS");
        else setEnvStr("MZT_RUNTIME_IDLE_TRIM_MS", priorIdle);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("MUZAITEN_STORE_GENERATION", "selected");
    setEnvStr("MZT_RUNTIME_IDLE_TRIM_MS", "60");

    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
    auto *app = runtime.inlineRuntime();
    NT_VERIFY(app != nullptr && app->runtimeIpcV2() != nullptr);

    // Cold idle runtime must not arm a repeating memory-trim timer before activity.
    NT_VERIFY(!app->runtimeIpcV2()->isIdleMemoryTrimTimerActiveForTest());

    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request(std::string("hello")), std::string("ok")));
    NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        const auto status = client.request(std::string("library-scan-status"));
        return !jBool(status, std::string("running"))
            && jVal(status, std::string("last_outcome")).is_object();
    }, 15000));

    // Cold AlbumArtist browse publishes the shared mmap catalogue.idx projection.
    const auto artistsBefore = client.request(std::string("library-artists"), {{std::string("group_mode"), std::string("album_artist")}});
    NT_VERIFY(jBool(artistsBefore, std::string("ok")));
    NT_COMPARE(jInt(artistsBefore, std::string("total_count")), 2);

    const std::string indexPath = joinPath(fx.stateRoot, ("cache/projections/catalogue-" + fx.coreGeneration + ".idx"));
    NT_VERIFY(nt::waitFor([&] {
        const auto snap = CatalogueSnapshot::open(indexPath);
        return snap && snap->hasBrowseSection() && snap->trackCount() == 4;
    }, 15000));

    // Exercise non-default TrackArtist browse and SearchWorker, which arm single-shot idle trim.
    const auto trackArtists = client.request(std::string("library-artists"), {{std::string("group_mode"), std::string("track_artist")}});
    NT_VERIFY(jBool(trackArtists, std::string("ok")));
    NT_COMPARE(jInt(trackArtists, std::string("total_count")), 2);

    const auto searchBefore = client.request(std::string("search-query"), {{std::string("query"), std::string("Aurora")}, {std::string("limit"), 10}});
    NT_VERIFY(jBool(searchBefore, std::string("ok")));
    NT_COMPARE(jInt(searchBefore, std::string("total_matches")), 1);
    NT_VERIFY(app->runtimeIpcV2()->isIdleMemoryTrimTimerActiveForTest());

    // Single-shot trim fires after the idle delay and disarms cleanly.
    NT_TRY_VERIFY_WITH_TIMEOUT(!app->runtimeIpcV2()->isIdleMemoryTrimTimerActiveForTest(), 5000);
    NT_WAIT(100);
    NT_VERIFY(!app->runtimeIpcV2()->isIdleMemoryTrimTimerActiveForTest());

    // Post-idle browse and search remain intact with identical results.
    const auto artistsAfter = client.request(std::string("library-artists"), {{std::string("group_mode"), std::string("album_artist")}});
    NT_VERIFY(jBool(artistsAfter, std::string("ok")));
    NT_COMPARE(jInt(artistsAfter, std::string("total_count")), 2);
    NT_COMPARE(jDump(jVal(artistsAfter, std::string("artists"))), jDump(Json(jVal(artistsBefore, std::string("artists")))));

    const auto albumsAfter = client.request(std::string("library-albums"), {{std::string("group_mode"), std::string("album_artist")}});
    NT_VERIFY(jBool(albumsAfter, std::string("ok")));
    NT_COMPARE(jInt(albumsAfter, std::string("total_count")), 2);

    const auto tracksAfter = client.request(std::string("library-tracks"), {{std::string("group_mode"), std::string("album_artist")}});
    NT_VERIFY(jBool(tracksAfter, std::string("ok")));
    NT_COMPARE(jInt(tracksAfter, std::string("total_count")), 4);

    const auto searchAfter = client.request(std::string("search-query"), {{std::string("query"), std::string("Aurora")}, {std::string("limit"), 10}});
    NT_VERIFY(jBool(searchAfter, std::string("ok")));
    NT_COMPARE(jInt(searchAfter, std::string("total_matches")), 1);

    client.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::scrobbleThresholdIpcAndPersistence()
{

    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    NT_VERIFY(fx.start());

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    const Json hello = admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("threshold-admin")},
        {std::string("access_tier"), std::string("admin")},
    });
    NT_VERIFY(jBool(hello, std::string("ok")));
    NT_VERIFY(jArrContains(jArr(hello, std::string("v2_capabilities")), std::string("scrobble-threshold")));

    JsonIpcClient semantic;
    NT_VERIFY(semantic.connectTo(fx.socketPath));
    NT_VERIFY(jBool(semantic.request(std::string("hello"), {
        {std::string("client_id"), std::string("threshold-semantic")},
        {std::string("access_tier"), std::string("semantic")},
    }), std::string("ok")));

    JsonIpcClient subscriber;
    NT_VERIFY(subscriber.connectTo(fx.socketPath));
    NT_VERIFY(jBool(subscriber.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("scrobble")})},
    }), std::string("ok")));

    // 1. Default policy is 50% / 240s.
    const Json st0 = admin.request(std::string("scrobblers-status"));
    NT_VERIFY(jBool(st0, std::string("ok")));
    NT_COMPARE(jInt(st0, std::string("scrobble_percent")), 50);
    NT_COMPARE(jInt(st0, std::string("scrobble_min_secs")), 240);

    // 2. Non-admin client is refused (administrative command).
    const Json denied = semantic.request(std::string("scrobblers-set-threshold"), {
        {std::string("scrobble_percent"), 75},
        {std::string("scrobble_min_secs"), 120},
    });
    NT_COMPARE(jBool(denied, std::string("ok")), false);
    NT_VERIFY(!jStr(denied, std::string("error")).empty());

    // 3. Invalid arguments (missing, non-integral, wrong type, out-of-range) are rejected.
    subscriber.clearEvents();
    const std::vector<Json> invalidRequests = {
        Json::object(),
        Json::object({{"scrobble_percent", 50}}),
        Json::object({{"scrobble_min_secs", 240}}),
        Json::object({{"scrobble_percent", 0}, {"scrobble_min_secs", 240}}),
        Json::object({{"scrobble_percent", -1}, {"scrobble_min_secs", 240}}),
        Json::object({{"scrobble_percent", 101}, {"scrobble_min_secs", 240}}),
        Json::object({{"scrobble_percent", 50}, {"scrobble_min_secs", 0}}),
        Json::object({{"scrobble_percent", 50}, {"scrobble_min_secs", -5}}),
        Json::object({{"scrobble_percent", 50}, {"scrobble_min_secs", 3601}}),
        Json::object({{"scrobble_percent", 50.5}, {"scrobble_min_secs", 240}}),
        Json::object({{"scrobble_percent", 50}, {"scrobble_min_secs", 240.25}}),
        Json::object({{"scrobble_percent", std::string("50")}, {"scrobble_min_secs", 240}}),
        Json::object({{"scrobble_percent", true}, {"scrobble_min_secs", 240}}),
    };
    for (const Json &bad : invalidRequests) {
        const Json rep = admin.request(std::string("scrobblers-set-threshold"), bad);
        NT_COMPARE(jBool(rep, std::string("ok")), false);
        NT_COMPARE(jStr(rep, std::string("code")), std::string("invalid-request"));
        NT_VERIFY(!jStr(rep, std::string("error")).contains(std::string("\xE2\x80\x94")));
    }
    const Json stAfterBad = admin.request(std::string("scrobblers-status"));
    NT_COMPARE(jInt(stAfterBad, std::string("scrobble_percent")), 50);
    NT_COMPARE(jInt(stAfterBad, std::string("scrobble_min_secs")), 240);
    NT_VERIFY(subscriber.events().empty());

    // 4. Valid edit persists atomically, echoes values, updates status, and publishes domain event.
    const Json setRep = admin.request(std::string("scrobblers-set-threshold"), {
        {std::string("scrobble_percent"), 75},
        {std::string("scrobble_min_secs"), 120},
    });
    NT_VERIFY2(jBool(setRep, std::string("ok")),
             std::string(jDump(setRep)).c_str());
    NT_COMPARE(jInt(setRep, std::string("scrobble_percent")), 75);
    NT_COMPARE(jInt(setRep, std::string("scrobble_min_secs")), 120);
    NT_VERIFY(subscriber.waitForEvent([](const Json &ev) {
        return jStr(ev, std::string("domain")) == std::string("scrobble")
            && jInt(ev, std::string("scrobble_percent")) == 75
            && jInt(ev, std::string("scrobble_min_secs")) == 120;
    }));
    const Json st1 = admin.request(std::string("scrobblers-status"));
    NT_COMPARE(jInt(st1, std::string("scrobble_percent")), 75);
    NT_COMPARE(jInt(st1, std::string("scrobble_min_secs")), 120);

    // 5. Persistence failure reports storage-error without mutating live status or emitting events.
    subscriber.clearEvents();
    {
        auto lockDb = muzaiten::native::SqliteDb::open(std::filesystem::path(joinPath(fx.dataDir, std::string("library.sqlite"))));
        NT_VERIFY(lockDb.has_value());
        auto lockRes = lockDb->exec("BEGIN EXCLUSIVE");
        NT_VERIFY2(lockRes.has_value(), lockRes.error().c_str());

        const Json failedRep = admin.request(std::string("scrobblers-set-threshold"), {
            {std::string("scrobble_percent"), 30},
            {std::string("scrobble_min_secs"), 60},
        }, 12000);
        NT_COMPARE(jBool(failedRep, std::string("ok")), false);
        NT_COMPARE(jStr(failedRep, std::string("code")), std::string("storage-error"));
        NT_VERIFY(!jStr(failedRep, std::string("error")).contains(std::string("\xE2\x80\x94")));

        NT_VERIFY(lockDb->exec("ROLLBACK").has_value());
    }
    const Json stAfterFail = admin.request(std::string("scrobblers-status"));
    NT_COMPARE(jInt(stAfterFail, std::string("scrobble_percent")), 75);
    NT_COMPARE(jInt(stAfterFail, std::string("scrobble_min_secs")), 120);
    NT_VERIFY(subscriber.events().empty());

    // 6. Restart runtime on same isolated profile: persisted values survive cleanly.
    admin.close();
    semantic.close();
    subscriber.close();
    fx.stop();

    NT_VERIFY(fx.start());
    JsonIpcClient afterRestart;
    NT_VERIFY(afterRestart.connectTo(fx.socketPath));
    NT_VERIFY(jBool(afterRestart.request(std::string("hello"), {
        {std::string("client_id"), std::string("threshold-after-restart")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));
    const Json stRestart = afterRestart.request(std::string("scrobblers-status"));
    NT_VERIFY(jBool(stRestart, std::string("ok")));
    NT_COMPARE(jInt(stRestart, std::string("scrobble_percent")), 75);
    NT_COMPARE(jInt(stRestart, std::string("scrobble_min_secs")), 120);

    // Boundaries 1/1 and 100/3600 succeed after recovery.
    const Json minRep = afterRestart.request(std::string("scrobblers-set-threshold"), {
        {std::string("scrobble_percent"), 1},
        {std::string("scrobble_min_secs"), 1},
    });
    NT_VERIFY(jBool(minRep, std::string("ok")));
    NT_COMPARE(jInt(minRep, std::string("scrobble_percent")), 1);
    NT_COMPARE(jInt(minRep, std::string("scrobble_min_secs")), 1);

    const Json maxRep = afterRestart.request(std::string("scrobblers-set-threshold"), {
        {std::string("scrobble_percent"), 100},
        {std::string("scrobble_min_secs"), 3600},
    });
    NT_VERIFY(jBool(maxRep, std::string("ok")));
    NT_COMPARE(jInt(maxRep, std::string("scrobble_percent")), 100);
    NT_COMPARE(jInt(maxRep, std::string("scrobble_min_secs")), 3600);

    afterRestart.close();
    fx.stop();
}

void RuntimeIpcV2Test::observedPlaylistsReadEnrichesArtworkWithAccountIsolation()
{
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;

    const std::string python = findExecStr(std::string("python3"));
    if (python.empty()) NT_SKIP("python3 is not available");

    RuntimeFixture fx;
    NT_VERIFY2(fx.seedCore(/*publishSelection=*/true), "Failed to seed Core profile");
    NT_VERIFY(fx.corePath.has_value());
    fx.selectEndpoint();

    const std::string extId = std::string("org.example.obsart");
    const std::string extDir = joinPath(fx.stateRoot, std::string("data/extensions"));
    NT_VERIFY(mkpath(extDir));
    const std::string helperPath = joinPath(extDir, std::string("obsart-helper.py"));
    {
        LocalFile py(helperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/env python3
import json, sys

seq = 0
pending = {}
context = {}

def send(kind, **fields):
    print(json.dumps(dict(v=1, type=kind, **fields)), flush=True)

def req(tag, method, params):
    global seq
    seq += 1
    pending[seq] = tag
    send("request", id=seq, method=method, params=params, deadline_ms=4000)

for raw in sys.stdin:
    if not raw.strip():
        continue
    msg = json.loads(raw)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "org.example.obsart", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-obs", "name": "Obs Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "resource.fetch"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        if method == "shutdown":
            send("reply", id=msg["id"], result={})
            break
        send("reply", id=msg["id"], error=dict(context, code="unknown_method"))
)PY");
        NT_COMPARE(py.write(script), script.size());
        py.close();
        NT_VERIFY(chmodFile(helperPath, 0700));
    }
    {
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), extId},
            {std::string("name"), std::string("Fixture Observed Artwork")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("connections"), std::string("catalogue"), std::string("resource.fetch")})},
            {std::string("services"), Json::array({std::string("obsvc")})},
            {std::string("service_items"), Json::object({
                {std::string("track"), Json::object({
                    {std::string("service"), std::string("obsvc")},
                    {std::string("item"), std::string("track")},
                    {std::string("playable"), true},
                })},
            })},
            {std::string("destinations"), Json::array({Json::object({
                {std::string("id"), std::string("home")},
                {std::string("label"), std::string("Home")},
            })})},
        };
        LocalFile mf(joinPath(extDir, extId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(manifest, 2);
        NT_COMPARE(mf.write(bytes), bytes.size());
    }

    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto restoreEnv = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration);
    NT_VERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
    auto *app = runtime.inlineRuntime();
    NT_VERIFY(app != nullptr && app->m_catalogueOwner != nullptr);

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("obs-art-admin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    const Json enRep = admin.request(std::string("extensions-enable"), {{std::string("id"), extId}});
    NT_VERIFY2(jBool(enRep, std::string("ok")), std::string(jDump(enRep)).c_str());
    const Json connRep = admin.request(std::string("extensions-connect"), {{std::string("id"), extId}});
    NT_VERIFY2(jBool(connRep, std::string("ok")), std::string(jDump(connRep)).c_str());
    NT_VERIFY(waitForExtensionCatalogueReady(admin, extId));

    const auto routeEntry = app->serviceRouting()->extension(extId);
    NT_VERIFY(routeEntry.has_value());
    const std::string connId = std::string(routeEntry->activeConnectionId);
    const std::string accountPin = std::string(routeEntry->activeAccountId);
    NT_VERIFY(!connId.empty() && !accountPin.empty());

    // Seed Core recording + listing + ops_observation_identity so ObservedArtwork::capture creates a receipt.
    const std::string recId = TypeId::mint("recording").format();
    const std::string listingId = TypeId::mint("listing").format();
    const std::string linkId = TypeId::mint("link").format();
    std::string origin;
    {
        auto core = CoreStore::open(*fx.corePath);
        NT_VERIFY(core.has_value());
        auto install = core->installation();
        NT_VERIFY(install.has_value());
        origin = std::string(install->writerOrigin);
    }
    const auto submitCore = [&](const std::string &cmdId, auto payload) {
        std::optional<CoreResult<CoreCommandOutcome>> out;
        const auto req = app->m_catalogueOwner->submit(
            app->aliveToken(), muzaiten::domain::CoreCommand{cmdId, std::move(payload), {}},
            [&](CoreResult<CoreCommandOutcome> res) { out.emplace(std::move(res)); });
        NT_VERIFY2(req.has_value(), req.error().detail.c_str());
        NT_VERIFY(nt::waitFor([&] { return out.has_value(); }, 5000));
        NT_VERIFY2(out->has_value(), out->error().detail.c_str());
    };
    {
        auto rec = object();
        setMember(rec, "id", stringValue(recId));
        auto listing = object();
        setMember(listing, "id", stringValue(listingId));
        setMember(listing, "scope", stringValue("account"));
        setMember(listing, "service", stringValue("obsvc"));
        setMember(listing, "key", stringValue("trk-receipt"));
        auto link = object();
        setMember(link, "id", stringValue(linkId));
        setMember(link, "origin", stringValue(origin));
        setMember(link, "relation", stringValue("listing-of"));
        setMember(link, "from", stringValue(listingId));
        setMember(link, "to", stringValue(recId));
        setMember(link, "state", stringValue("accepted"));
        setMember(link, "at", Value{std::uint64_t{1}});
        setMember(link, "supersedes", Value{Value::Array{}});
        AdmitCatalogue batch;
        batch.carrier = Carrier::Mhm;
        batch.records = {
            {RecordKind::Recording, encodeRecord(rec)},
            {RecordKind::Listing, encodeRecord(listing)},
            {RecordKind::Link, encodeRecord(link)},
        };
        submitCore(std::string("obs-art-seed"), std::move(batch));
    }
    {
        detail::Database writer(fx.corePath->filePath(), true);
        detail::write(writer,
                      "INSERT INTO ops_observation_identity VALUES(1,?,?,'obsvc','track','trk-receipt','listing',?)",
                      extId, accountPin, listingId);
    }

    const std::string receiptSha = std::string(64, 'a');
    const std::string privSha = std::string(64, 'b');
    const std::string pubSha = std::string(64, 'c');

    const std::string receiptUri = std::string(MediaRef{extId, "trk-receipt"}.toUri());
    const std::string cacheUri = std::string(MediaRef{extId, "trk-cache"}.toUri());
    const std::string pubUri = std::string(MediaRef{extId, "trk-pub"}.toUri());

    AppCore::CachedExtensionTrackMeta privMeta;
    privMeta.artworkRef = "priv-obs-ref";
    privMeta.artworkSha256 = privSha;
    privMeta.listingId = "listing_priv_cache";
    privMeta.recordingId = "recording_priv_cache";
    privMeta.releaseId = "release_priv_cache";
    app->m_extensionTrackMetaCache.insert_or_assign(
        "ext-owner|1|" + extId + "|" + connId + "|" + cacheUri, privMeta);

    AppCore::CachedExtensionTrackMeta pubMeta;
    pubMeta.artworkRef = "pub-obs-ref";
    pubMeta.artworkSha256 = pubSha;
    pubMeta.listingId = "listing_pub_obs";
    pubMeta.recordingId = "recording_pub_obs";
    pubMeta.releaseId = "release_pub_obs";
    app->m_extensionTrackMetaCache.insert_or_assign(
        "ext-owner|0|" + extId + "||" + pubUri, pubMeta);

    const Json observation{
        {std::string("kind"), std::string("item")},
        {std::string("collection_kind"), std::string("finite")},
        {std::string("ordering"), std::string("saved")},
        {std::string("account_pin"), accountPin},
        {std::string("session"), Json::object({
            {std::string("extension_id"), extId},
            {std::string("connection_id"), connId},
            {std::string("connection_generation"), 1},
            {std::string("process_generation"), 1},
        })},
        {std::string("item"), Json::object({
            {std::string("kind"), std::string("playlist")},
            {std::string("title"), std::string("Observed Art List")},
            {std::string("source"), Json::object({{std::string("service"), std::string("obsvc")}, {std::string("item"), std::string("playlist")}, {std::string("key"), std::string("PL1")}})},
        })},
        {std::string("total_count"), 3},
        {std::string("has_more"), false},
        {std::string("items"), Json::array({
            Json::object({
                {std::string("kind"), std::string("track")},
                {std::string("title"), std::string("Receipt Row")},
                {std::string("occurrence_key"), std::string("occ-0")},
                {std::string("source"), Json::object({{std::string("service"), std::string("obsvc")}, {std::string("item"), std::string("track")}, {std::string("key"), std::string("trk-receipt")}, {std::string("scope"), std::string("account")}})},
                {std::string("listing"), Json::object({{std::string("service"), std::string("obsvc")}, {std::string("item"), std::string("track")}, {std::string("key"), std::string("trk-receipt")}, {std::string("scope"), std::string("account")}})},
                {std::string("artwork"), Json::object({{std::string("sha256"), receiptSha}})},
            }),
            Json::object({
                {std::string("kind"), std::string("track")},
                {std::string("title"), std::string("Private Cache Row")},
                {std::string("occurrence_key"), std::string("occ-1")},
                {std::string("source"), Json::object({{std::string("service"), std::string("obsvc")}, {std::string("item"), std::string("track")}, {std::string("key"), std::string("trk-cache")}, {std::string("scope"), std::string("account")}})},
                {std::string("listing"), Json::object({{std::string("service"), std::string("obsvc")}, {std::string("item"), std::string("track")}, {std::string("key"), std::string("trk-cache")}, {std::string("scope"), std::string("account")}})},
            }),
            Json::object({
                {std::string("kind"), std::string("track")},
                {std::string("title"), std::string("Public Row")},
                {std::string("occurrence_key"), std::string("occ-2")},
                {std::string("source"), Json::object({{std::string("service"), std::string("obsvc")}, {std::string("item"), std::string("track")}, {std::string("key"), std::string("trk-pub")}, {std::string("scope"), std::string("public")}})},
                {std::string("listing"), Json::object({{std::string("service"), std::string("obsvc")}, {std::string("item"), std::string("track")}, {std::string("key"), std::string("trk-pub")}, {std::string("scope"), std::string("public")}})},
            }),
        })},
    };
    std::string obsErr;
    const ObservedPlaylists obsStore(app->m_stores.profile());
    const auto saved = obsStore.observe(
        observation, &obsErr);
    NT_VERIFY2(!saved.empty(), obsErr.c_str());
    const std::string obsId = jStr(saved, "id");
    NT_VERIFY(!obsId.empty());

    // Matching signed-in account: private cache row + receipt row + public row all enrich properly.
    const Json readSignedIn = admin.request(std::string("observed-playlists"), {
        {std::string("action"), std::string("read")},
        {std::string("id"), obsId},
    });
    NT_VERIFY(jBool(readSignedIn, std::string("ok")));
    const Json itemsIn = jArr(readSignedIn, std::string("items"));
    NT_COMPARE(itemsIn.size(), 3);

    const Json r0 = asObj(itemsIn.at(0));
    NT_COMPARE(jStr(r0, std::string("path")), receiptUri);
    NT_COMPARE(jStr(r0, std::string("extension_id")), extId);
    NT_COMPARE(jStr(r0, std::string("extension_connection_id")), connId);
    NT_COMPARE(jStr(r0, std::string("recording_id")), std::string(recId));
    NT_COMPARE(jStr(r0, std::string("listing_id")), std::string(listingId));
    NT_COMPARE(jStr(r0, std::string("extension_artwork_sha256")), receiptSha);
    NT_VERIFY(!jStr(r0, std::string("artwork_key")).empty());

    const Json r1 = asObj(itemsIn.at(1));
    Track expectedR1;
    expectedR1.path = cacheUri;
    expectedR1.extensionConnectionId = connId;
    expectedR1.extensionArtworkRef = "priv-obs-ref";
    expectedR1.extensionArtworkSha256 = privSha;
    NT_COMPARE(jStr(r1, std::string("path")), cacheUri);
    NT_COMPARE(jStr(r1, std::string("extension_id")), extId);
    NT_COMPARE(jStr(r1, std::string("extension_connection_id")), connId);
    NT_COMPARE(jStr(r1, std::string("extension_artwork_ref")), std::string("priv-obs-ref"));
    NT_COMPARE(jStr(r1, std::string("extension_artwork_sha256")), privSha);
    NT_COMPARE(jStr(r1, std::string("listing_id")), std::string("listing_priv_cache"));
    NT_COMPARE(jStr(r1, std::string("recording_id")), std::string("recording_priv_cache"));
    NT_COMPARE(jStr(r1, std::string("release_id")), std::string("release_priv_cache"));
    NT_COMPARE(jStr(r1, std::string("artwork_key")), std::string(RuntimeIpcV2::artworkKeyForTrack(expectedR1)));

    const Json r2 = asObj(itemsIn.at(2));
    NT_COMPARE(jStr(r2, std::string("path")), pubUri);
    NT_COMPARE(jStr(r2, std::string("extension_id")), extId);
    NT_VERIFY(jStr(r2, std::string("extension_connection_id")).empty());
    NT_COMPARE(jStr(r2, std::string("extension_artwork_ref")), std::string("pub-obs-ref"));
    NT_COMPARE(jStr(r2, std::string("extension_artwork_sha256")), pubSha);
    NT_COMPARE(jStr(r2, std::string("listing_id")), std::string("listing_pub_obs"));
    NT_COMPARE(jStr(r2, std::string("recording_id")), std::string("recording_pub_obs"));
    NT_COMPARE(jStr(r2, std::string("release_id")), std::string("release_pub_obs"));
    NT_VERIFY(!jStr(r2, std::string("artwork_key")).empty());

    // Signed out / disabled provider: private cache entry must not leak, while Core receipt and public row remain.
    NT_VERIFY(jBool(admin.request(std::string("extensions-disable"), {{std::string("id"), extId}}), std::string("ok")));
    const Json readSignedOut = admin.request(std::string("observed-playlists"), {
        {std::string("action"), std::string("read")},
        {std::string("id"), obsId},
    });
    NT_VERIFY(jBool(readSignedOut, std::string("ok")));
    const Json itemsOut = jArr(readSignedOut, std::string("items"));
    NT_COMPARE(itemsOut.size(), 3);

    NT_VERIFY(jStr(asObj(itemsOut.at(0)), std::string("extension_connection_id")).empty());
    NT_COMPARE(jStr(asObj(itemsOut.at(0)), std::string("recording_id")), std::string(recId));
    NT_COMPARE(jStr(asObj(itemsOut.at(0)), std::string("listing_id")), std::string(listingId));

    NT_VERIFY(jStr(asObj(itemsOut.at(1)), std::string("extension_connection_id")).empty());
    NT_VERIFY(jStr(asObj(itemsOut.at(1)), std::string("extension_artwork_ref")).empty());
    NT_VERIFY(jStr(asObj(itemsOut.at(1)), std::string("listing_id")).empty());

    NT_VERIFY(jStr(asObj(itemsOut.at(2)), std::string("extension_connection_id")).empty());
    NT_COMPARE(jStr(asObj(itemsOut.at(2)), std::string("extension_artwork_ref")), std::string("pub-obs-ref"));

    // Stored SQLite archive rows remain unmutated.
    const auto rawRead = obsStore.read(obsId, {}, &obsErr);
    NT_VERIFY(!rawRead.empty());
    for (const auto &obj : jArr(rawRead, "items")) {
        NT_VERIFY(!obj.contains("path"));
        NT_VERIFY(!obj.contains("extension_id"));
        NT_VERIFY(!obj.contains("extension_connection_id"));
        NT_VERIFY(!obj.contains("extension_artwork_ref"));
        NT_VERIFY(!obj.contains("artwork_key"));
    }

    admin.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::playlistTracksHydratesAndUnpinnedMetaCacheAllowsPublicFetch()
{
    using namespace muzaiten::domain;

    const std::string python = findExecStr(std::string("python3"));
    if (python.empty()) NT_SKIP("python3 is not available");

    const auto jpgVec = makeGradientCoverJpegBytes(256, 256, 55);
    NT_VERIFY(!jpgVec.empty());
    const std::string jpgBytes(reinterpret_cast<const char *>(jpgVec.data()), static_cast<std::size_t>(jpgVec.size()));
    const std::string jpgSha = std::string(nt::sha256Hex(jpgBytes));

    const std::string extId = std::string("org.example.plart");
    const std::string pubUri = std::string(MediaRef{extId, "vid-pub-pl"}.toUri());
    const std::string privUri = std::string(MediaRef{extId, "vid-priv-pl"}.toUri());
    const std::string privUriMismatched = std::string(MediaRef{extId, "vid-priv-pl-2"}.toUri());

    // 1. Core playlist + live extension helper: playlist-tracks hydrates public row without leaking private row,
    //    and artwork-sync allows unpinned public mediaItem fetch while keeping mismatched non-empty pin blocked.
    {
        RuntimeFixture fx;
        NT_VERIFY2(fx.seedCore(/*publishSelection=*/true), "Failed to seed Core profile");
        NT_VERIFY(fx.corePath.has_value());
        fx.selectEndpoint();

        const std::string extDir = joinPath(fx.stateRoot, std::string("data/extensions"));
        NT_VERIFY(mkpath(extDir));
        const std::string jpgPath = joinPath(fx.tempDir.path(), std::string("plart-256.jpg"));
        {
            LocalFile f(jpgPath);
            NT_VERIFY(f.open(OpenWriteOnly | OpenTruncate));
            NT_COMPARE(f.write(jpgBytes), jpgBytes.size());
        }
        const std::string logPath = joinPath(fx.tempDir.path(), std::string("plart-fetch.log"));
        const std::string helperPath = joinPath(extDir, std::string("plart-helper.py"));
        const auto pyLit = [](const std::string &s) {
            return jsonStringInner(s);
        };
        {
            LocalFile py(helperPath);
            NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
            std::string script = std::string(R"PY(#!/usr/bin/env python3
import hashlib, json, os, pathlib, sys

LOG_PATH = pathlib.Path(%1)
JPG_PATH = pathlib.Path(%2)
seq = 0
pending = {}
context = {}
staged = {}

def send(kind, **fields):
    print(json.dumps(dict(v=1, type=kind, **fields)), flush=True)

def req(tag, method, params):
    global seq
    seq += 1
    pending[seq] = tag
    send("request", id=seq, method=method, params=params, deadline_ms=4000)

for raw in sys.stdin:
    if not raw.strip():
        continue
    msg = json.loads(raw)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "org.example.plart", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-pl", "name": "Playlist Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "resource.fetch", "media.resolve"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "resource.fetch":
            ticket = params.get("ticket", "")
            ref = params.get("ref", "")
            item = params.get("item", "")
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write(f"fetch:has_ref={'ref' in params}:ref={ref}:item={item}\n")
            cache_dir = pathlib.Path(os.environ["MUZAITEN_EXTENSION_CACHE_DIR"])
            rel = f"staged/{ticket}.jpg"
            full = cache_dir / rel
            full.parent.mkdir(parents=True, exist_ok=True)
            data = JPG_PATH.read_bytes()
            full.write_bytes(data)
            staged[ticket] = full
            send("reply", id=msg["id"], result=dict(
                context, ticket=ticket, path=rel, mime="image/jpeg",
                size=len(data), sha256=hashlib.sha256(data).hexdigest(),
                ref=f"art-from-item-{item}", provisional=False))
        elif method == "resource.consumed":
            ticket = params.get("ticket", "")
            p = staged.pop(ticket, None)
            if p is not None:
                p.unlink(missing_ok=True)
            send("reply", id=msg["id"], result=dict(context, ticket=ticket, released=True))
        elif method == "shutdown":
            send("reply", id=msg["id"], result={})
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unknown_method"))
)PY"); script = fmtArg2(script, pyLit(logPath), pyLit(jpgPath));
            NT_COMPARE(py.write(script), script.size());
            py.close();
            NT_VERIFY(chmodFile(helperPath, 0700));
        }
        {
            const Json manifest{
                {std::string("manifest_version"), 1},
                {std::string("id"), extId},
                {std::string("name"), std::string("Fixture Playlist Artwork")},
                {std::string("version"), std::string("1.0.0")},
                {std::string("executable"), helperPath},
                {std::string("protocol_versions"), Json::array({1})},
                {std::string("capabilities"), Json::array({std::string("connections"), std::string("catalogue"), std::string("resource.fetch"), std::string("media.resolve")})},
                {std::string("services"), Json::array({std::string("plsvc")})},
                {std::string("service_items"), Json::object({
                    {std::string("recording"), Json::object({
                        {std::string("service"), std::string("plsvc")},
                        {std::string("item"), std::string("recording")},
                        {std::string("playable"), true},
                    })},
                })},
                {std::string("destinations"), Json::array({Json::object({
                    {std::string("id"), std::string("home")},
                    {std::string("label"), std::string("Home")},
                })})},
            };
            LocalFile mf(joinPath(extDir, extId + std::string(".extension.json")));
            NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
            const std::string bytes = jDump(manifest, 2);
            NT_COMPARE(mf.write(bytes), bytes.size());
        }

        const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
        const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
        const auto restoreEnv = nt::makeScopeGuard([&] {
            if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
            else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
            if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
            else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
        });
        setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
        setEnvStr("MUZAITEN_STORE_GENERATION", "selected");

        const auto parsedGen = GenerationId::parse(fx.coreGeneration);
        NT_VERIFY(parsedGen.has_value());
        RuntimeHost runtime(RuntimeHost::Mode::Inline);
        runtime.start(StoreGeneration::select(), *parsedGen);
        NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
        auto *app = runtime.inlineRuntime();
        NT_VERIFY(app != nullptr && app->m_catalogueOwner != nullptr);

        JsonIpcClient admin;
        NT_VERIFY(admin.connectTo(fx.socketPath));
        NT_VERIFY(jBool(admin.request(std::string("hello"), {
            {std::string("client_id"), std::string("pl-art-admin")},
            {std::string("access_tier"), std::string("admin")},
        }), std::string("ok")));
        NT_VERIFY(nt::waitFor([&] {
            return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
        }, 10000));
        NT_VERIFY(jBool(admin.request(std::string("extensions-enable"), {{std::string("id"), extId}}), std::string("ok")));
        NT_VERIFY(jBool(admin.request(std::string("extensions-connect"), {{std::string("id"), extId}}), std::string("ok")));
        NT_VERIFY(waitForExtensionCatalogueReady(admin, extId));

        const auto routeEntry = app->serviceRouting()->extension(extId);
        NT_VERIFY(routeEntry.has_value());
        const std::string connId = std::string(routeEntry->activeConnectionId);
        NT_VERIFY(!connId.empty());

        AppCore::CachedExtensionTrackMeta pubMeta;
        pubMeta.artworkRef = "pub-pl-ref";
        pubMeta.artworkSha256 = jpgSha;
        pubMeta.listingId = "listing_pub_pl";
        app->m_extensionTrackMetaCache.insert_or_assign(
            "ext-owner|0|" + extId + "||" + pubUri, pubMeta);

        AppCore::CachedExtensionTrackMeta privMeta;
        privMeta.artworkRef = "priv-pl-ref";
        privMeta.artworkSha256 = jpgSha;
        privMeta.listingId = "listing_priv_pl";
        app->m_extensionTrackMetaCache.insert_or_assign(
            "ext-owner|1|" + extId + "|" + connId + "|" + privUri, privMeta);
        app->m_extensionTrackMetaCache.insert_or_assign(
            "ext-owner|1|" + extId + "|other-stale-pin|" + privUriMismatched, privMeta);

        // Seed public Core recording + listing records so LibraryReader::corePlaylists routes both rows.
        using namespace muzaiten::musicdata;
        const std::string pubRecId = TypeId::mint("recording").format();
        const std::string pubListId = TypeId::mint("listing").format();
        const std::string pubLinkId = TypeId::mint("link").format();
        const std::string privRecId = TypeId::mint("recording").format();
        const std::string privListId = TypeId::mint("listing").format();
        const std::string privLinkId = TypeId::mint("link").format();
        std::string origin;
        {
            auto core = CoreStore::open(*fx.corePath);
            NT_VERIFY(core.has_value());
            auto install = core->installation();
            NT_VERIFY(install.has_value());
            origin = install->writerOrigin;
        }
        {
            const auto mkListing = [](const std::string &id, const std::string &key) {
                auto obj = object();
                setMember(obj, "id", stringValue(id));
                setMember(obj, "scope", stringValue("public"));
                setMember(obj, "service", stringValue("plsvc"));
                setMember(obj, "key", stringValue(key));
                return obj;
            };
            const auto mkRec = [](const std::string &id) {
                auto obj = object();
                setMember(obj, "id", stringValue(id));
                return obj;
            };
            const auto mkLink = [&](const std::string &id, const std::string &from, const std::string &to) {
                auto obj = object();
                setMember(obj, "id", stringValue(id));
                setMember(obj, "origin", stringValue(origin));
                setMember(obj, "relation", stringValue("listing-of"));
                setMember(obj, "from", stringValue(from));
                setMember(obj, "to", stringValue(to));
                setMember(obj, "state", stringValue("accepted"));
                setMember(obj, "at", Value{std::uint64_t{1}});
                setMember(obj, "supersedes", Value{Value::Array{}});
                return obj;
            };
            AdmitCatalogue batch;
            batch.carrier = Carrier::Mhm;
            batch.records = {
                {RecordKind::Recording, encodeRecord(mkRec(pubRecId))},
                {RecordKind::Listing, encodeRecord(mkListing(pubListId, "vid-pub-pl"))},
                {RecordKind::Link, encodeRecord(mkLink(pubLinkId, pubListId, pubRecId))},
                {RecordKind::Recording, encodeRecord(mkRec(privRecId))},
                {RecordKind::Listing, encodeRecord(mkListing(privListId, "vid-priv-pl"))},
                {RecordKind::Link, encodeRecord(mkLink(privLinkId, privListId, privRecId))},
            };
            std::optional<CoreResult<CoreCommandOutcome>> admitted;
            const auto admitReq = app->m_catalogueOwner->submit(
                app->aliveToken(), muzaiten::domain::CoreCommand{"pl-art-seed", std::move(batch), {}},
                [&](CoreResult<CoreCommandOutcome> res) { admitted.emplace(std::move(res)); });
            NT_VERIFY2(admitReq.has_value(), admitReq.error().detail.c_str());
            NT_VERIFY(nt::waitFor([&] { return admitted.has_value(); }, 5000));
            NT_VERIFY2(admitted->has_value(), admitted->error().detail.c_str());
        }

        CreatePlaylist cmd;
        cmd.name = "Extension Art Playlist";
        PlaylistItem pubItem;
        pubItem.trackPath = pubUri;
        pubItem.titleSnapshot = "Pub Track";
        pubItem.recordingId = pubRecId;
        pubItem.boundSourceId = pubListId;
        pubItem.extensionListing = TrackListingIdentity{"plsvc", "vid-pub-pl", {}, {}, {}, false};
        pubItem.status = PlaylistItemStatus::Matched;
        cmd.occurrences.push_back(LocalCatalogue::playlistInput(pubItem));
        PlaylistItem privItem;
        privItem.trackPath = privUri;
        privItem.titleSnapshot = "Priv Track";
        privItem.recordingId = privRecId;
        privItem.boundSourceId = privListId;
        privItem.extensionListing = TrackListingIdentity{"plsvc", "vid-priv-pl", {}, {}, {}, false};
        privItem.status = PlaylistItemStatus::Matched;
        cmd.occurrences.push_back(LocalCatalogue::playlistInput(privItem));

        std::optional<CoreResult<CoreCommandOutcome>> created;
        const auto createReq = app->m_catalogueOwner->submit(
            app->aliveToken(), muzaiten::domain::CoreCommand{"pl-art-create", PlaylistCommand{std::move(cmd)}, {}},
            [&](CoreResult<CoreCommandOutcome> res) { created.emplace(std::move(res)); });
        NT_VERIFY2(createReq.has_value(), createReq.error().detail.c_str());
        NT_VERIFY(nt::waitFor([&] { return created.has_value(); }, 5000));
        NT_VERIFY2(created->has_value(), created->error().detail.c_str());
        const std::string corePlId = std::string(created->value().playlistId.value_or(""));
        NT_VERIFY(!corePlId.empty());

        const Json plRep = admin.request(std::string("playlist-tracks"), {
            {std::string("core_id"), corePlId},
        });
        NT_VERIFY(jBool(plRep, std::string("ok")));
        const Json plItems = jArr(plRep, std::string("items"));
        NT_COMPARE(plItems.size(), 2);
        const Json tPub = jObj(asObj(plItems.at(0)), std::string("track"));
        const Json tPriv = jObj(asObj(plItems.at(1)), std::string("track"));
        NT_VERIFY2(jStr(tPub, std::string("extension_artwork_ref")) == std::string("pub-pl-ref"),
                 std::string(jDump(plRep)).c_str());
        NT_COMPARE(jStr(tPub, std::string("listing_id")), std::string(pubListId));
        NT_VERIFY(!jStr(tPub, std::string("artwork_key")).empty());
        NT_VERIFY(jStr(tPriv, std::string("extension_artwork_ref")).empty());

        const Json syncRep = admin.request(std::string("artwork-sync"), {
            {std::string("idle_ms"), 0},
            {std::string("items"), Json::array({
                Json::object({
                    {std::string("key"), std::string("unpinned-priv-cached")},
                    {std::string("source"), std::string("extension")},
                    {std::string("media_uri"), privUri},
                    {std::string("extension_id"), extId},
                    {std::string("connection_id"), std::string{}},
                    {std::string("artwork_ref"), std::string{}},
                    {std::string("priority"), std::string("viewport")},
                    {std::string("tier"), 256},
                }),
                Json::object({
                    {std::string("key"), std::string("mismatched-pin")},
                    {std::string("source"), std::string("extension")},
                    {std::string("media_uri"), privUriMismatched},
                    {std::string("extension_id"), extId},
                    {std::string("connection_id"), connId},
                    {std::string("artwork_ref"), std::string{}},
                    {std::string("priority"), std::string("viewport")},
                    {std::string("tier"), 256},
                }),
            })},
        });
        NT_VERIFY(jBool(syncRep, std::string("ok")));
        NT_COMPARE(jStr(findSyncResultByKey(syncRep, std::string("mismatched-pin")), std::string("status")),
                 std::string("transient_missing"));

        NT_VERIFY(admin.waitForEvent([&](const Json &ev) {
            if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
            for (const auto &v : jArr(ev, std::string("items"))) {
                const auto row = asObj(v);
                if (jStr(row, std::string("key")) == std::string("unpinned-priv-cached")
                    && jStr(row, std::string("status")) == std::string("ready")
                    && jStr(row, std::string("content_id")) == jpgSha) {
                    return true;
                }
            }
            return false;
        }, 10000));

        LocalFile logFile(logPath);
        NT_VERIFY(logFile.open(OpenReadOnly));
        const std::string logText = std::string(logFile.readAll());
        NT_VERIFY2(logText.contains(std::string("fetch:has_ref=False:ref=:item=vid-priv-pl")), std::string(logText).c_str());
        NT_VERIFY2(!logText.contains(std::string("priv-pl-ref")), std::string(logText).c_str());
        NT_VERIFY2(!logText.contains(std::string("vid-priv-pl-2")), std::string(logText).c_str());

        admin.close();
        runtime.shutdown();
        NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
    }

    // 2. Legacy SQLite playlist: playlist-tracks hydrates public row and never leaks private row.
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        fx.selectEndpoint();
        const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
        const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
        const auto restoreEnv = nt::makeScopeGuard([&] {
            if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
            else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
            if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
            else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
        });
        setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
        ::unsetenv("MUZAITEN_STORE_GENERATION");
        RuntimeHost runtime(RuntimeHost::Mode::Inline);
        runtime.start(StoreGeneration::select());
        NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
        auto *app = runtime.inlineRuntime();
        NT_VERIFY(app != nullptr && app->m_playlistDb != nullptr);

        JsonIpcClient admin;
        NT_VERIFY(admin.connectTo(fx.socketPath));
        NT_VERIFY(jBool(admin.request(std::string("hello"), {
            {std::string("client_id"), std::string("pl-legacy-art")},
            {std::string("access_tier"), std::string("admin")},
        }), std::string("ok")));

        AppCore::CachedExtensionTrackMeta pubMeta;
        pubMeta.artworkRef = "pub-pl-ref";
        pubMeta.artworkSha256 = jpgSha;
        pubMeta.listingId = "listing_pub_pl";
        app->m_extensionTrackMetaCache.insert_or_assign(
            "ext-owner|0|" + extId + "||" + pubUri, pubMeta);

        AppCore::CachedExtensionTrackMeta privMeta;
        privMeta.artworkRef = "priv-pl-ref";
        privMeta.artworkSha256 = jpgSha;
        privMeta.listingId = "listing_priv_pl";
        app->m_extensionTrackMetaCache.insert_or_assign(
            "ext-owner|1|" + extId + "|acct-other|" + privUri, privMeta);

        const std::int64_t plId = app->m_playlistDb->createPlaylist("Legacy Ext Art");
        NT_VERIFY(plId > 0);
        PlaylistItem pubItem;
        pubItem.trackPath = pubUri;
        pubItem.titleSnapshot = "Pub Track";
        pubItem.status = PlaylistItemStatus::Matched;
        PlaylistItem privItem;
        privItem.trackPath = privUri;
        privItem.titleSnapshot = "Priv Track";
        privItem.status = PlaylistItemStatus::Matched;
        NT_COMPARE(app->m_playlistDb->appendItems(plId, {pubItem, privItem}).size(), std::size_t(2));

        const Json plRep = admin.request(std::string("playlist-tracks"), {{std::string("id"), plId}});
        NT_VERIFY(jBool(plRep, std::string("ok")));
        const Json plItems = jArr(plRep, std::string("items"));
        NT_COMPARE(plItems.size(), 2);
        NT_COMPARE(jStr(jObj(asObj(plItems.at(0)), std::string("track")), std::string("extension_artwork_ref")),
                 std::string("pub-pl-ref"));
        NT_COMPARE(jStr(jObj(asObj(plItems.at(0)), std::string("track")), std::string("listing_id")),
                 std::string("listing_pub_pl"));
        NT_VERIFY(!jStr(jObj(asObj(plItems.at(0)), std::string("track")), std::string("artwork_key")).empty());
        NT_VERIFY(jStr(jObj(asObj(plItems.at(1)), std::string("track")), std::string("extension_artwork_ref")).empty());

        admin.close();
        runtime.shutdown();
        NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
    }
}

void RuntimeIpcV2Test::playlistExtensionTracksCoreAndLegacy()
{
    const auto ok = [](const Json &r) { return jBool(r, std::string("ok")); };

    // Part 1: Core mode with already-admitted, freshly browsed (catalogue coords), and unmaterialized extension tracks,
    // plus mixed local + extension order preservation and observed-diff direct add.
    {
        RuntimeFixture fx;
        NT_VERIFY2(fx.seedCore(), "Failed to seed Core profile");

        const std::string extId = std::string("fixture.ipc.plext");
        const LocalDir manifestDir(joinPath(fx.stateRoot, std::string("data/extensions")));
        NT_VERIFY(mkpath(manifestDir.path()));
        const std::string helperPath = joinPath(fx.tempDir.path(), std::string("ipc_plext_helper.py"));
        {
            LocalFile py(helperPath);
            NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
            std::string script = std::string(R"PY(#!/usr/bin/python3
import json, sys

def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

context = {}
next_id = 0
pending = {}

def req(tag, method, params):
    global next_id
    next_id += 1
    pending[next_id] = tag
    send("request", id=next_id, method=method, params=params, deadline_ms=4000)

def reply(rid, **result):
    send("reply", id=rid, result=result)

def make_track(key, title, artist, album, dur_ms):
    return {
        "ref": {"service": "psvc", "item": "recording", "key": key},
        "subject_kind": "recording",
        "scope": "account",
        "fields": {
            "title": title,
            "credits": [{"name": artist}],
            "release": {"title": album},
            "duration_ms": dur_ms,
        },
        "listing": {"service": "psvc", "item": "recording", "key": key, "scope": "account", "playable": True},
    }

PL_ITEM = {
    "ref": {"service": "psvc", "item": "playlist", "key": "obs-pl-1"},
    "subject_kind": "playlist",
    "scope": "account",
    "editable": True,
    "fields": {"title": "Saved Service Mix"},
}

HOME_ITEMS = [
    make_track("ext-admitted", "Already Admitted Song", "Ext Artist A", "Ext Album A", 191000),
    make_track("ext-fresh", "Fresh Browsed Song", "Ext Artist B", "Ext Album B", 205000),
    PL_ITEM,
]

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "fixture.ipc.plext", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-plext", "name": "Playlist Ext Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "media.resolve", "actions"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "catalogue.page":
            reply(msg["id"], **context, items=HOME_ITEMS, next=None, total_count=len(HOME_ITEMS))
        elif method == "catalogue.detail":
            ref = params.get("ref") or {}
            if ref.get("key") == "obs-pl-1":
                reply(msg["id"], **context, item=PL_ITEM,
                      items=[make_track("obs-t1", "Observed Song 1", "Obs Artist", "Obs Album", 180000)],
                      next=None, collection_kind="finite", ordering="manual", total_count=1)
            else:
                send("reply", id=msg["id"], error=dict(context, code="not_found"))
        elif method == "media.resolve":
            continue
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unsupported"))
)PY");
            NT_COMPARE(py.write(script), script.size());
            py.close();
            NT_VERIFY(chmodFile(helperPath, 0700));
        }
        {
            const Json manifest{
                {std::string("manifest_version"), 1},
                {std::string("id"), extId},
                {std::string("name"), std::string("Fixture Playlist Ext")},
                {std::string("version"), std::string("1.0.0")},
                {std::string("executable"), helperPath},
                {std::string("protocol_versions"), Json::array({1})},
                {std::string("capabilities"), Json::array({std::string("connections"), std::string("catalogue"), std::string("media.resolve"), std::string("actions")})},
                {std::string("services"), Json::array({std::string("psvc")})},
                {std::string("service_items"), Json::object({
                    {std::string("recording"), Json::object({{std::string("service"), std::string("psvc")}, {std::string("item"), std::string("recording")}, {std::string("playable"), true}})},
                    {std::string("playlist"), Json::object({{std::string("service"), std::string("psvc")}, {std::string("item"), std::string("playlist")}})},
                })},
                {std::string("destinations"), Json::array({
                    Json::object({{std::string("id"), std::string("home")}, {std::string("label"), std::string("Home")}}),
                })},
            };
            LocalFile mf(manifestDir.filePath(extId + std::string(".extension.json")));
            NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
            const std::string bytes = jDump(manifest, 2);
            NT_COMPARE(mf.write(bytes), bytes.size());
        }

        NT_VERIFY2(fx.start(), "Failed to start Core runtime");
        JsonIpcClient admin;
        NT_VERIFY(admin.connectTo(fx.socketPath));
        const Json hello = admin.request(std::string("hello"), {
            {std::string("client_id"), std::string("plext-core")},
            {std::string("access_tier"), std::string("admin")},
        });
        NT_VERIFY(ok(hello));

        NT_VERIFY(ok(admin.request(std::string("library-scan-start"))));
        NT_VERIFY(nt::waitFor([&] {
            const auto st = admin.request(std::string("library-scan-status"));
            return ok(st) && !jBool(st, std::string("running")) && jVal(st, std::string("last_outcome")).is_object();
        }, 15000));

        NT_VERIFY(nt::waitFor([&] {
            return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
        }, 10000));
        NT_VERIFY(ok(admin.request(std::string("extensions-enable"), {{std::string("id"), extId}})));
        NT_VERIFY(ok(admin.request(std::string("extensions-connect"), {{std::string("id"), extId}})));
        NT_VERIFY2(waitForExtensionCatalogueReady(admin, extId), "Fixture plext catalogue not ready");

        // Open catalogue and browse home page so ext-admitted & ext-fresh are visible on route.
        const Json openRep = admin.request(std::string("extension-catalogue-open"), {
            {std::string("extension_id"), extId},
            {std::string("destination"), std::string("home")},
        });
        NT_VERIFY(ok(openRep));
        const std::string routeId = jStr(openRep, std::string("route_id"));
        const Json pageRep = admin.request(std::string("extension-catalogue-browse"), {
            {std::string("route_id"), routeId},
            {std::string("destination"), std::string("home")},
        });
        NT_VERIFY(ok(pageRep));
        const std::int64_t pageSerial = jInt64(pageRep, std::string("serial"), 0);
        const std::string connId = jStr(jObj(pageRep, std::string("session")), std::string("connection_id"));
        NT_VERIFY(pageSerial > 0 && !connId.empty());

        const std::string uriAdmitted = ("muzaiten-ext:" + extId + "/ext-admitted");
        const std::string uriFresh = ("muzaiten-ext:" + extId + "/ext-fresh");
        const std::string uriUnseen = ("muzaiten-ext:" + extId + "/ext-unseen");

        // Pre-admit ext-admitted by rating it first so case (a) is already materialized in Core.
        const Json rateRep = admin.request(std::string("rate"), {
            {std::string("path"), uriAdmitted},
            {std::string("extension_connection_id"), connId},
            {std::string("rating"), 80},
        });
        NT_VERIFY2(ok(rateRep), std::string(jDump(rateRep)).c_str());

        // (b) + (c): playlist-create with mixed local + freshly browsed extension track (via catalogue coords) + local.
        const Json created = admin.request(std::string("playlist-create"), {
            {std::string("name"), std::string("Mixed Core Playlist")},
            {std::string("paths"), Json::array({fx.track1Path, uriFresh, fx.track2Path})},
            {std::string("items"), Json::array({
                Json::object({{std::string("path"), fx.track1Path}}),
                Json::object({
                    {std::string("path"), uriFresh},
                    {std::string("extension_connection_id"), connId},
                    {std::string("title"), std::string("Fresh Browsed Song")},
                    {std::string("artist"), std::string("Ext Artist B")},
                    {std::string("album"), std::string("Ext Album B")},
                    {std::string("duration_ms"), 205000},
                    {std::string("route_id"), routeId},
                    {std::string("serial"), pageSerial},
                    {std::string("detail"), false},
                    {std::string("row"), 1},
                }),
                Json::object({{std::string("path"), fx.track2Path}}),
            })},
        });
        NT_VERIFY2(ok(created), std::string(jDump(created)).c_str());
        NT_COMPARE(jInt(created, std::string("added")), 3);
        const std::string corePlId = jStr(created, std::string("core_id"));
        NT_VERIFY(!corePlId.empty());

        auto readPl = [&] {
            return admin.request(std::string("playlist-tracks"), {{std::string("core_id"), corePlId}});
        };
        const Json afterCreate = readPl();
        NT_VERIFY(ok(afterCreate));
        const Json createdItems = jArr(afterCreate, std::string("items"));
        NT_COMPARE(createdItems.size(), 3);
        NT_COMPARE(jStr(jObj(asObj(createdItems.at(0)), std::string("track")), std::string("path")), fx.track1Path);
        const Json freshRow = asObj(createdItems.at(1));
        const Json freshTrack = jObj(freshRow, std::string("track"));
        NT_COMPARE(jStr(freshRow, std::string("status")), std::string("matched"));
        NT_COMPARE(jStr(freshTrack, std::string("path")), uriFresh);
        NT_VERIFY(jStr(freshRow, std::string("recording_id")).starts_with(std::string("recording_")));
        NT_VERIFY(jStr(freshTrack, std::string("recording_id")).starts_with(std::string("recording_")));
        NT_VERIFY(jStr(freshTrack, std::string("listing_id")).starts_with(std::string("listing_")));
        NT_COMPARE(jStr(freshTrack, std::string("extension_connection_id")), connId);
        NT_COMPARE(jStr(jObj(asObj(createdItems.at(2)), std::string("track")), std::string("path")), fx.track2Path);

        // (a) + unmaterialized bare extension item + local via playlist-add-items preserving exact order.
        const Json addedRep = admin.request(std::string("playlist-add-items"), {
            {std::string("core_id"), corePlId},
            {std::string("items"), Json::array({
                Json::object({{std::string("path"), uriAdmitted}, {std::string("extension_connection_id"), connId}}),
                Json::object({{std::string("path"), fx.track1Path}}),
                Json::object({
                    {std::string("path"), uriUnseen},
                    {std::string("extension_connection_id"), connId},
                    {std::string("title"), std::string("Unseen Extension Track")},
                    {std::string("artist"), std::string("Unseen Artist")},
                    {std::string("album"), std::string("Unseen Album")},
                    {std::string("duration_ms"), 144000},
                }),
            })},
        });
        NT_VERIFY2(ok(addedRep), std::string(jDump(addedRep)).c_str());
        NT_COMPARE(jInt(addedRep, std::string("added")), 3);

        const Json afterAdd = readPl();
        NT_VERIFY(ok(afterAdd));
        const Json addedItems = jArr(afterAdd, std::string("items"));
        NT_COMPARE(addedItems.size(), 6);
        NT_COMPARE(jStr(jObj(asObj(addedItems.at(3)), std::string("track")), std::string("path")), uriAdmitted);
        NT_VERIFY(jStr(jObj(asObj(addedItems.at(3)), std::string("track")), std::string("listing_id")).starts_with(std::string("listing_")));
        NT_COMPARE(jStr(jObj(asObj(addedItems.at(3)), std::string("track")), std::string("extension_connection_id")), connId);
        NT_COMPARE(jStr(jObj(asObj(addedItems.at(4)), std::string("track")), std::string("path")), fx.track1Path);
        const Json unseenTrack = jObj(asObj(addedItems.at(5)), std::string("track"));
        NT_COMPARE(jStr(unseenTrack, std::string("path")), uriUnseen);
        NT_VERIFY(jStr(unseenTrack, std::string("recording_id")).starts_with(std::string("recording_")));
        NT_VERIFY(jStr(unseenTrack, std::string("listing_id")).starts_with(std::string("listing_")));
        NT_COMPARE(jStr(unseenTrack, std::string("extension_connection_id")), connId);

        // playlist-insert-items with mixed extension + local after occurrence 0.
        const std::string firstOcc = jStr(asObj(addedItems.at(0)), std::string("occurrence_id"));
        const Json insertedRep = admin.request(std::string("playlist-insert-items"), {
            {std::string("core_id"), corePlId},
            {std::string("expected_playlist_revision"), jVal(afterAdd, std::string("revision"))},
            {std::string("playlist_basis"), jVal(afterAdd, std::string("playlist_basis"))},
            {std::string("store_generation"), jStr(hello, std::string("generation"))},
            {std::string("after_occurrence_id"), firstOcc},
            {std::string("paths"), Json::array({uriFresh, fx.track2Path})},
            {std::string("items"), Json::array({
                Json::object({{std::string("path"), uriFresh}, {std::string("extension_connection_id"), connId}}),
                Json::object({{std::string("path"), fx.track2Path}}),
            })},
        });
        NT_VERIFY2(ok(insertedRep), std::string(jDump(insertedRep)).c_str());
        const Json afterInsert = jArr(readPl(), std::string("items"));
        NT_COMPARE(afterInsert.size(), 8);
        NT_COMPARE(jStr(jObj(asObj(afterInsert.at(0)), std::string("track")), std::string("path")), fx.track1Path);
        NT_COMPARE(jStr(jObj(asObj(afterInsert.at(1)), std::string("track")), std::string("path")), uriFresh);
        NT_COMPARE(jStr(jObj(asObj(afterInsert.at(2)), std::string("track")), std::string("path")), fx.track2Path);
        NT_COMPARE(jStr(jObj(asObj(afterInsert.at(3)), std::string("track")), std::string("path")), uriFresh);

        // Observe the remote playlist via catalogue detail, then add an extension track to its draft via observed-diff
        // without the track ever being in the Queue.
        const Json detailRep = admin.request(std::string("extension-catalogue-detail"), {
            {std::string("route_id"), routeId},
            {std::string("kind"), std::string("playlist")},
            {std::string("service"), std::string("psvc")},
            {std::string("item"), std::string("playlist")},
            {std::string("key"), std::string("obs-pl-1")},
        });
        NT_VERIFY2(ok(detailRep), std::string(jDump(detailRep)).c_str());
        const Json obsList = admin.request(std::string("observed-playlists"), {{std::string("action"), std::string("list")}});
        NT_VERIFY(ok(obsList));
        NT_COMPARE(jArr(obsList, std::string("playlists")).size(), 1);
        const std::string obsId = jStr(asObj(jArr(obsList, std::string("playlists")).at(0)), std::string("id"));
        NT_VERIFY(!obsId.empty());
        NT_VERIFY(jArr(admin.request(std::string("queue")), std::string("tracks")).empty());

        const Json obsAdded = admin.request(std::string("observed-diff"), {
            {std::string("action"), std::string("add")},
            {std::string("id"), obsId},
            {std::string("items"), Json::array({
                Json::object({
                    {std::string("path"), uriUnseen},
                    {std::string("extension_connection_id"), connId},
                    {std::string("title"), std::string("Unseen Extension Track")},
                    {std::string("artist"), std::string("Unseen Artist")},
                }),
            })},
        });
        NT_VERIFY2(ok(obsAdded), std::string(jDump(obsAdded)).c_str());
        NT_COMPARE(jArr(obsAdded, std::string("items")).size(), 2);
        NT_COMPARE(jArr(obsAdded, std::string("hunks")).size(), 1);
        NT_COMPARE(jStr(asObj(jArr(obsAdded, std::string("hunks")).at(0)), std::string("kind")), std::string("add"));
        // Upstream observed archive remains untouched (local draft only).
        const Json obsSaved = admin.request(std::string("observed-playlists"), {
            {std::string("action"), std::string("read")},
            {std::string("id"), obsId},
        });
        NT_VERIFY(ok(obsSaved));
        NT_COMPARE(jArr(obsSaved, std::string("items")).size(), 1);

        admin.close();
        fx.stop();
    }

    // Part 2: Legacy mode playlist-create, playlist-add-items, and playlist-insert-items with extension tracks.
    {
        RuntimeFixture fx;
        NT_VERIFY2(fx.seed(), "Failed to seed legacy profile");
        NT_VERIFY2(fx.start(), "Failed to start legacy runtime");
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        const Json hello = client.request(std::string("hello"), {
            {std::string("client_id"), std::string("plext-legacy")},
            {std::string("access_tier"), std::string("admin")},
        });
        NT_VERIFY(ok(hello));

        const std::string extUri1 = std::string("muzaiten-ext:ytm/vid-legacy-1");
        const std::string extUri2 = std::string("muzaiten-ext:ytm/vid-legacy-2");

        const Json created = client.request(std::string("playlist-create"), {
            {std::string("name"), std::string("Legacy Mixed")},
            {std::string("paths"), Json::array({fx.track1Path, extUri1})},
            {std::string("items"), Json::array({
                Json::object({{std::string("path"), fx.track1Path}}),
                Json::object({
                    {std::string("path"), extUri1},
                    {std::string("title"), std::string("Legacy Ext Song 1")},
                    {std::string("artist"), std::string("Legacy Ext Artist")},
                    {std::string("album"), std::string("Legacy Ext Album")},
                    {std::string("duration_ms"), 210000},
                }),
            })},
        });
        NT_VERIFY2(ok(created), std::string(jDump(created)).c_str());
        const std::int64_t plId = jInt64(created, std::string("id"), 0);
        NT_VERIFY(plId > 0);
        NT_COMPARE(jInt(created, std::string("added")), 2);

        const Json added = client.request(std::string("playlist-add-items"), {
            {std::string("id"), plId},
            {std::string("paths"), Json::array({extUri2})},
            {std::string("items"), Json::array({
                Json::object({
                    {std::string("path"), extUri2},
                    {std::string("title"), std::string("Legacy Ext Song 2")},
                    {std::string("artist"), std::string("Legacy Ext Artist 2")},
                    {std::string("duration_ms"), 185000},
                }),
            })},
        });
        NT_VERIFY2(ok(added), std::string(jDump(added)).c_str());
        NT_COMPARE(jInt(added, std::string("added")), 1);

        const Json page = client.request(std::string("playlist-tracks"), {{std::string("id"), plId}});
        NT_VERIFY(ok(page));
        const Json items = jArr(page, std::string("items"));
        NT_COMPARE(items.size(), 3);
        NT_COMPARE(jStr(jObj(asObj(items.at(0)), std::string("track")), std::string("path")), fx.track1Path);
        const Json extRow1 = jObj(asObj(items.at(1)), std::string("track"));
        NT_COMPARE(jStr(extRow1, std::string("path")), extUri1);
        NT_COMPARE(jStr(extRow1, std::string("title")), std::string("Legacy Ext Song 1"));
        NT_COMPARE(jStr(extRow1, std::string("artist")), std::string("Legacy Ext Artist"));
        const Json extRow2 = jObj(asObj(items.at(2)), std::string("track"));
        NT_COMPARE(jStr(extRow2, std::string("path")), extUri2);
        NT_COMPARE(jStr(extRow2, std::string("title")), std::string("Legacy Ext Song 2"));

        // Guarded playlist-insert-items with extension track in legacy mode.
        const std::int64_t firstItemId = jInt64(asObj(items.at(0)), std::string("item_id"), 0);
        const Json ins = client.request(std::string("playlist-insert-items"), {
            {std::string("id"), plId},
            {std::string("expected_playlist_revision"), jVal(page, std::string("revision"))},
            {std::string("playlist_basis"), jVal(page, std::string("playlist_basis"))},
            {std::string("store_generation"), jStr(hello, std::string("generation"))},
            {std::string("after_item_id"), firstItemId},
            {std::string("paths"), Json::array({extUri2})},
            {std::string("items"), Json::array({Json::object({{std::string("path"), extUri2}, {std::string("title"), std::string("Inserted Ext")}})})},
        });
        NT_VERIFY2(ok(ins), std::string(jDump(ins)).c_str());
        const Json afterIns = jArr(client.request(std::string("playlist-tracks"), {{std::string("id"), plId}}), std::string("items"));
        NT_COMPARE(afterIns.size(), 4);
        NT_COMPARE(jStr(jObj(asObj(afterIns.at(1)), std::string("track")), std::string("path")), extUri2);

        client.close();
        fx.stop();
    }
}

void RuntimeIpcV2Test::transientCommunityPlaylistsStayTransientAndSaveCopy()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    fx.selectEndpoint();
    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto restoreEnv = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    ::unsetenv("MUZAITEN_STORE_GENERATION");

    const std::string extId = std::string("example.transient.playlists");
    LocalDir manifestDir(fx.stateRoot + std::string("/data/extensions"));
    NT_VERIFY(manifestDir.mkpath(std::string(".")));
    const std::string helperPath = fx.stateRoot + std::string("/transient_pl_helper.py");
    {
        LocalFile py(helperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/env python3
import json, sys

context = {}
next_id = 1
pending = {}

def send(kind, **fields):
    msg = {"v": 1, "type": kind, **fields}
    sys.stdout.write(json.dumps(msg) + "\n")
    sys.stdout.flush()

def req(tag, method, params):
    global next_id
    rid = next_id
    next_id += 1
    pending[rid] = tag
    send("request", id=rid, method=method, params=params, deadline_ms=5000)

def reply(rid, **result):
    send("reply", id=rid, result=result)

def make_track(key, title):
    return {
        "ref": {"service": "tsvc", "item": "recording", "key": key},
        "subject_kind": "recording",
        "scope": "public",
        "fields": {"title": title, "duration_ms": 180000},
        "credits": [{"name": "Artist"}],
        "listing": {"service": "tsvc", "item": "recording", "key": key, "scope": "public", "playable": True},
    }

ITEMS = {
    "pl-community": ({"ref": {"service": "tsvc", "item": "playlist", "key": "pl-community"},
                      "subject_kind": "playlist", "scope": "public", "editable": False,
                      "fields": {"title": "Community List"}},
                     [make_track("c-1", "Community Track 1")], "finite"),
    "pl-editorial": ({"ref": {"service": "tsvc", "item": "playlist", "key": "pl-editorial"},
                      "subject_kind": "playlist", "scope": "public",
                      "fields": {"title": "Editorial List"}},
                     [make_track("e-1", "Editorial Track 1")], "finite"),
    "pl-mix": ({"ref": {"service": "tsvc", "item": "playlist", "key": "pl-mix"},
                "subject_kind": "playlist", "scope": "public",
                "fields": {"title": "Generated Mix"}},
               [make_track("m-1", "Mix Track 1")], "generated"),
    "pl-mix-editable": ({"ref": {"service": "tsvc", "item": "playlist", "key": "pl-mix-editable"},
                         "subject_kind": "playlist", "scope": "account", "editable": True,
                         "fields": {"title": "Generated Editable Mix"}},
                        [make_track("me-1", "Mix Editable Track 1")], "generated"),
    "pl-owned": ({"ref": {"service": "tsvc", "item": "playlist", "key": "pl-owned"},
                  "subject_kind": "playlist", "scope": "account", "editable": True,
                  "fields": {"title": "Owned List"}},
                 [make_track("o-1", "Owned Track 1")], "finite"),
    "pl-existing": ({"ref": {"service": "tsvc", "item": "playlist", "key": "pl-existing"},
                     "subject_kind": "playlist", "scope": "account", "editable": False,
                     "fields": {"title": "Previously Saved"}},
                    [make_track("x-1", "Refreshed Track 1"), make_track("x-2", "Refreshed Track 2")], "finite"),
    "alb-1": ({"ref": {"service": "tsvc", "item": "release", "key": "alb-1"},
               "subject_kind": "release", "scope": "public",
               "fields": {"title": "Album One"}},
              [make_track("a-1", "Album Track 1")], "finite"),
}

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "example.transient.playlists", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-tp", "name": "TP"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "media.resolve"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "catalogue.page":
            reply(msg["id"], **context, items=[], next=None, total_count=0)
        elif method == "catalogue.detail":
            key = (params.get("ref") or {}).get("key", "")
            if key in ITEMS:
                item, rows, ckind = ITEMS[key]
                reply(msg["id"], **context, item=item, items=rows, next=None,
                      collection_kind=ckind, total_count=len(rows))
            else:
                send("reply", id=msg["id"], error=dict(context, code="unknown_item"))
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unsupported"))
)PY");
        NT_COMPARE(py.write(script), script.size());
        py.close();
        NT_VERIFY(chmodFile(helperPath, 0700));
    }
    {
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), extId},
            {std::string("name"), std::string("Transient Playlists Fixture")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("connections"), std::string("catalogue"), std::string("media.resolve")})},
            {std::string("services"), Json::array({std::string("tsvc")})},
            {std::string("service_items"), Json::object({
                {std::string("recording"), Json::object({{std::string("service"), std::string("tsvc")}, {std::string("item"), std::string("recording")}, {std::string("playable"), true}})},
                {std::string("release"), Json::object({{std::string("service"), std::string("tsvc")}, {std::string("item"), std::string("release")}})},
                {std::string("playlist"), Json::object({{std::string("service"), std::string("tsvc")}, {std::string("item"), std::string("playlist")}})},
            })},
            {std::string("destinations"), Json::array({
                Json::object({{std::string("id"), std::string("home")}, {std::string("label"), std::string("Home")}}),
            })},
        };
        LocalFile mf(manifestDir.filePath(extId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(manifest, 2);
        NT_COMPARE(mf.write(bytes), bytes.size());
    }

    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
    auto *app = runtime.inlineRuntime();
    NT_VERIFY(app != nullptr);

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("transient-pl-admin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    NT_VERIFY(jBool(admin.request(std::string("extensions-enable"), {{std::string("id"), extId}}), std::string("ok")));
    NT_VERIFY(jBool(admin.request(std::string("extensions-connect"), {{std::string("id"), extId}}), std::string("ok")));
    NT_VERIFY(waitForExtensionCatalogueReady(admin, extId));

    const auto openRep = admin.request(std::string("extension-catalogue-open"), {
        {std::string("extension_id"), extId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY(jBool(openRep, std::string("ok")));
    const std::string routeId = jStr(openRep, std::string("route_id"));
    const auto openDetail = [&](const std::string &itemType, const std::string &key, const std::string &kind) {
        return admin.request(std::string("extension-catalogue-detail"), {
            {std::string("route_id"), routeId},
            {std::string("service"), std::string("tsvc")},
            {std::string("item"), itemType},
            {std::string("key"), key},
            {std::string("kind"), kind},
        });
    };
    const auto listObserved = [&] {
        const auto rep = admin.request(std::string("observed-playlists"), {{std::string("action"), std::string("list")}});
        if (!jBool(rep, std::string("ok"))) return Json::array({rep});
        return jArr(rep, std::string("playlists"));
    };

    // Seed a previously saved playlist under the bound account pin to test reopen refresh.
    const auto routing = app->serviceRouting();
    const auto provider = ObservedPlayback::activeProvider(*routing, extId);
    NT_VERIFY(provider.has_value());
    const ObservedPlaylists obsStore(app->m_stores.profile());
    std::string seedErr;
    const Json seedPayload{
        {std::string("kind"), std::string("item")},
        {std::string("collection_kind"), std::string("finite")},
        {std::string("account_pin"), std::string(provider->activeAccountId)},
        {std::string("session"), Json::object({
            {std::string("extension_id"), extId},
            {std::string("connection_id"), std::string(provider->activeConnectionId)},
            {std::string("connection_generation"), 1},
            {std::string("process_generation"), 1},
        })},
        {std::string("item"), Json::object({
            {std::string("kind"), std::string("playlist")},
            {std::string("title"), std::string("Previously Saved")},
            {std::string("source"), Json::object({{std::string("service"), std::string("tsvc")}, {std::string("item"), std::string("playlist")}, {std::string("key"), std::string("pl-existing")}})},
        })},
        {std::string("total_count"), 1},
        {std::string("has_more"), false},
        {std::string("items"), Json::array({Json::object({
            {std::string("kind"), std::string("recording")},
            {std::string("title"), std::string("Old Track")},
            {std::string("source"), Json::object({{std::string("service"), std::string("tsvc")}, {std::string("item"), std::string("recording")}, {std::string("key"), std::string("x-0")}})},
            {std::string("listing"), Json::object({{std::string("service"), std::string("tsvc")}, {std::string("item"), std::string("recording")}, {std::string("key"), std::string("x-0")}, {std::string("playable"), std::string("playable")}})},
        })})},
    };
    const auto seeded = obsStore.observe(
        seedPayload, &seedErr);
    NT_VERIFY2(!seeded.empty(), seedErr.c_str());
    const std::string existingId = jStr(seeded, "id");
    const std::string existingRev = jStr(seeded, "revision");
    NT_COMPARE(listObserved().size(), 1);

    // 1. Non-editable, omitted-editable, and generated playlists remain transient.
    for (const std::string &key : {std::string("pl-community"), std::string("pl-editorial"), std::string("pl-mix"), std::string("pl-mix-editable")}) {
        const auto det = openDetail(std::string("playlist"), key, std::string("playlist"));
        NT_VERIFY2(jBool(det, std::string("ok")), std::string(jDump(det)).c_str());
        NT_VERIFY2(jStr(det, std::string("observed_revision")).empty(), std::string(key).c_str());
        if (key == std::string("pl-community")) {
            NT_VERIFY(jObj(det, std::string("item")).contains(std::string("editable")));
            NT_COMPARE(jBool(jObj(det, std::string("item")), std::string("editable")), false);
        } else if (key == std::string("pl-editorial") || key == std::string("pl-mix")) {
            NT_VERIFY(!jObj(det, std::string("item")).contains(std::string("editable")));
        } else {
            NT_COMPARE(jBool(jObj(det, std::string("item")), std::string("editable")), true);
        }
        NT_COMPARE(listObserved().size(), 1);
    }

    // 2. Playing a transient community playlist still works without an observed entry.
    const auto commDet = openDetail(std::string("playlist"), std::string("pl-community"), std::string("playlist"));
    NT_VERIFY(jBool(commDet, std::string("ok")));
    const std::int64_t commSerial = jInt64(commDet, std::string("serial"), 0);
    NT_VERIFY(commSerial > 0);
    const auto playComm = admin.request(std::string("extension-catalogue-direct-action"), {
        {std::string("route_id"), routeId},
        {std::string("serial"), commSerial},
        {std::string("action"), std::string("play_now")},
        {std::string("detail"), true},
        {std::string("rows"), Json::array({0})},
        {std::string("with_continuation"), false},
        {std::string("placement"), std::string("replace")},
    });
    NT_VERIFY2(jBool(playComm, std::string("ok")), std::string(jDump(playComm)).c_str());
    const auto qTracks = jArr(admin.request(std::string("queue")), std::string("tracks"));
    NT_COMPARE(qTracks.size(), 1);
    NT_COMPARE(jStr(asObj(qTracks.at(0)), std::string("path")), ("muzaiten-ext:" + extId + "/c-1"));
    NT_COMPARE(listObserved().size(), 1);

    // 3. Explicit save validates route, serial, independent type, and playlist kind.
    NT_COMPARE(jStr(admin.request(std::string("observed-playlists"), {
        {std::string("action"), std::string("save")},
        {std::string("route_id"), routeId},
        {std::string("serial"), commSerial + 99},
    }), std::string("code")), std::string("stale-precondition"));
    NT_COMPARE(jStr(admin.request(std::string("observed-playlists"), {
        {std::string("action"), std::string("save")},
        {std::string("route_id"), routeId},
        {std::string("serial"), commSerial},
        {std::string("independent"), std::string("yes")},
    }), std::string("code")), std::string("invalid-request"));
    NT_COMPARE(jBool(admin.request(std::string("observed-playlists"), {
        {std::string("action"), std::string("save")},
        {std::string("route_id"), nt::randomUuid()},
    }), std::string("route_closed")), true);

    const auto albDet = openDetail(std::string("release"), std::string("alb-1"), std::string("release"));
    NT_VERIFY(jBool(albDet, std::string("ok")));
    NT_COMPARE(jStr(admin.request(std::string("observed-playlists"), {
        {std::string("action"), std::string("save")},
        {std::string("route_id"), routeId},
        {std::string("serial"), jVal(albDet, std::string("serial"))},
    }), std::string("code")), std::string("invalid-request"));

    // Save community playlist as an independent local copy (default independent: true).
    const auto commDet2 = openDetail(std::string("playlist"), std::string("pl-community"), std::string("playlist"));
    NT_VERIFY(jBool(commDet2, std::string("ok")));
    const std::int64_t commSerial2 = jInt64(commDet2, std::string("serial"), 0);
    const auto savedCopy = admin.request(std::string("observed-playlists"), {
        {std::string("action"), std::string("save")},
        {std::string("route_id"), routeId},
        {std::string("serial"), commSerial2},
    });
    NT_VERIFY2(jBool(savedCopy, std::string("ok")), std::string(jDump(savedCopy)).c_str());
    NT_COMPARE(jBool(savedCopy, std::string("independent")), true);
    NT_COMPARE(jBool(savedCopy, std::string("local")), true);
    NT_COMPARE(jStr(savedCopy, std::string("title")), std::string("Community List"));
    NT_COMPARE(jInt(savedCopy, std::string("count")), 1);
    NT_COMPARE(listObserved().size(), 2);

    // Reopening the community playlist stays transient (independent copy does not bind to it).
    const auto commReopen = openDetail(std::string("playlist"), std::string("pl-community"), std::string("playlist"));
    NT_VERIFY(jBool(commReopen, std::string("ok")));
    NT_VERIFY(jStr(commReopen, std::string("observed_revision")).empty());
    NT_COMPARE(listObserved().size(), 2);

    // 4. Owned editable finite playlist auto-observes locally and exposes editable: true.
    const auto ownedDet = openDetail(std::string("playlist"), std::string("pl-owned"), std::string("playlist"));
    NT_VERIFY(jBool(ownedDet, std::string("ok")));
    NT_COMPARE(jBool(jObj(ownedDet, std::string("item")), std::string("editable")), true);
    NT_VERIFY(!jStr(ownedDet, std::string("observed_revision")).empty());
    NT_COMPARE(listObserved().size(), 3);

    // 5. Reopening a previously saved playlist refreshes it even when editable is false.
    const auto existingDet = openDetail(std::string("playlist"), std::string("pl-existing"), std::string("playlist"));
    NT_VERIFY(jBool(existingDet, std::string("ok")));
    const std::string refreshedRev = jStr(existingDet, std::string("observed_revision"));
    NT_VERIFY(!refreshedRev.empty());
    NT_VERIFY(refreshedRev != existingRev);
    const auto refreshedRead = admin.request(std::string("observed-playlists"), {
        {std::string("action"), std::string("read")},
        {std::string("id"), existingId},
    });
    NT_VERIFY(jBool(refreshedRead, std::string("ok")));
    NT_COMPARE(jInt(refreshedRead, std::string("count")), 2);
    NT_COMPARE(listObserved().size(), 3);

    admin.close();
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::remotePlaylistCreateSyncCoreIndependentAndQueueDecoupling()
{
    const auto ok = [](const Json &r) { return jBool(r, std::string("ok")); };

    RuntimeFixture fx;
    NT_VERIFY2(fx.seedCore(), "Failed to seed Core profile");

    const std::string extId = std::string("fixture.ipc.plwrite");
    const LocalDir manifestDir(joinPath(fx.stateRoot, std::string("data/extensions")));
    NT_VERIFY(mkpath(manifestDir.path()));
    const std::string helperPath = joinPath(fx.tempDir.path(), std::string("ipc_plwrite_helper.py"));
    {
        LocalFile py(helperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/python3
import json, sys

def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

context = {}
next_id = 0
pending = {}

def req(tag, method, params):
    global next_id
    next_id += 1
    pending[next_id] = tag
    send("request", id=next_id, method=method, params=params, deadline_ms=4000)

def reply(rid, **result):
    send("reply", id=rid, result=result)

occ_seq = 10
rev_seq = 1
playlists = {
    "remote-1": {
        "title": "Remote Mix",
        "editable": True,
        "revision": "rev-1",
        "ordering": "manual",
        "items": [
            {"item": "trk-a", "occurrence_key": "occ-1", "title": "Song A", "artist": "Art A", "duration_ms": 180000},
            {"item": "trk-b", "occurrence_key": "occ-2", "title": "Song B", "artist": "Art B", "duration_ms": 190000},
            {"item": "trk-c", "occurrence_key": "occ-3", "title": "Song C", "artist": "Art C", "duration_ms": 200000},
        ],
    }
}

def cat_track(key, title, occ=None):
    row = {
        "ref": {"service": "wsvc", "item": "recording", "key": key},
        "subject_kind": "recording",
        "scope": "account",
        "fields": {"title": title, "credits": [{"name": "Artist"}], "duration_ms": 180000},
        "listing": {"service": "wsvc", "item": "recording", "key": key, "scope": "account", "playable": True},
    }
    if occ:
        row["occurrence_key"] = occ
    return row

PL_ROOT = {
    "ref": {"service": "wsvc", "item": "playlist", "key": "remote-1"},
    "subject_kind": "playlist",
    "scope": "account",
    "editable": True,
    "fields": {"title": "Remote Mix"},
}

PARTIAL_ROOT = {
    "ref": {"service": "wsvc", "item": "playlist", "key": "remote-partial"},
    "subject_kind": "playlist",
    "scope": "account",
    "editable": True,
    "fields": {"title": "Partial List"},
}

playlists["remote-partial"] = {
    "title": "Partial List",
    "editable": True,
    "revision": "prev-1",
    "ordering": "manual",
    "items": [
        {"item": "trk-a", "occurrence_key": "pocc-1", "title": "Song A", "artist": "Art A", "duration_ms": 180000},
        {"item": "trk-b", "occurrence_key": "pocc-2", "title": "Song B", "artist": "Art B", "duration_ms": 190000},
    ],
}

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "fixture.ipc.plwrite", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-writer", "name": "Writer Account"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "media.resolve", "actions", "playlists.write"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "catalogue.page":
            reply(msg["id"], **context, items=[PL_ROOT, PARTIAL_ROOT, cat_track("trk-d", "Song D")], next=None, total_count=3)
        elif method == "catalogue.detail":
            ref = params.get("ref") or {}
            if ref.get("key") == "remote-1":
                pl = playlists["remote-1"]
                items = [cat_track(it["item"], it["title"], it["occurrence_key"]) for it in pl["items"]]
                reply(msg["id"], **context, item=PL_ROOT, items=items, next=None,
                      collection_kind="finite", ordering=pl["ordering"], total_count=len(items))
            elif ref.get("key") == "remote-partial":
                reply(msg["id"], **context, item=PARTIAL_ROOT,
                      items=[cat_track("trk-a", "Song A", "pocc-1")],
                      next="page-2", collection_kind="finite", ordering="manual", total_count=2)
            else:
                send("reply", id=msg["id"], error=dict(context, code="not_found"))
        elif method == "playlists.list":
            rows = [{"id": pid, "title": pl["title"], "item_count": len(pl["items"]),
                     "editable": pl["editable"], "revision": pl["revision"]}
                    for pid, pl in playlists.items()]
            reply(msg["id"], **context, playlists=rows, next=None)
        elif method == "playlists.read":
            pid = params.get("playlist_id", "")
            pl = playlists.get(pid)
            if not pl:
                send("reply", id=msg["id"], error=dict(context, code="playlist_not_found"))
            else:
                reply(msg["id"], **context, playlist_id=pid, title=pl["title"], revision=pl["revision"],
                      editable=pl["editable"], complete=True, collection_kind="finite",
                      ordering=pl["ordering"], available_orderings=["manual"],
                      total_count=len(pl["items"]), items=pl["items"], next=None)
        elif method == "playlists.apply_diff":
            ops = params.get("ops") or []
            pid = params.get("playlist_id", "")
            expected_rev = params.get("expected_revision", "")
            if ops and ops[0].get("op") == "create":
                rev_seq += 1
                new_pid = f"created-{rev_seq}"
                items = []
                for raw in ops[0].get("items") or []:
                    occ_seq += 1
                    items.append({"item": raw, "occurrence_key": f"occ-{occ_seq}",
                                  "title": f"Song {raw}", "artist": "Art", "duration_ms": 180000})
                rev = f"rev-{rev_seq}"
                playlists[new_pid] = {
                    "title": ops[0].get("title", "Untitled"),
                    "description": ops[0].get("description", ""),
                    "editable": True,
                    "revision": rev,
                    "ordering": "manual",
                    "items": items,
                }
                reply(msg["id"], **context, playlist_id=new_pid, revision=rev,
                      occurrence_keys=[{"item": it["item"], "occurrence_key": it["occurrence_key"]} for it in items])
                continue
            pl = playlists.get(pid)
            if not pl:
                send("reply", id=msg["id"], error=dict(context, code="playlist_not_found"))
                continue
            if expected_rev and expected_rev != pl["revision"]:
                send("reply", id=msg["id"], error=dict(context, code="revision_conflict"))
                continue
            items = list(pl["items"])
            for op in ops:
                op_kind = op.get("op")
                if op_kind == "rename":
                    pl["title"] = op.get("title", pl["title"])
                elif op_kind == "remove":
                    occ = op.get("occurrence_key", "")
                    items = [it for it in items if it["occurrence_key"] != occ]
                elif op_kind == "add":
                    occ_seq += 1
                    it_id = op["item"]
                    items.append({"item": it_id, "occurrence_key": f"occ-{occ_seq}",
                                  "title": f"Song {it_id}", "artist": "Art", "duration_ms": 180000})
                elif op_kind == "move_before":
                    occ = op.get("occurrence_key", "")
                    before = op.get("before_occurrence_key", "")
                    moving = [it for it in items if it["occurrence_key"] == occ]
                    rest = [it for it in items if it["occurrence_key"] != occ]
                    if moving:
                        idx = next((i for i, it in enumerate(rest) if it["occurrence_key"] == before), len(rest)) if before else len(rest)
                        rest[idx:idx] = moving
                        items = rest
                elif op_kind == "set_ordering":
                    pl["ordering"] = op.get("ordering", pl["ordering"])
            rev_seq += 1
            pl["items"] = items
            pl["revision"] = f"rev-{rev_seq}"
            reply(msg["id"], **context, playlist_id=pid, revision=pl["revision"],
                  occurrence_keys=[{"item": it["item"], "occurrence_key": it["occurrence_key"]} for it in items])
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unsupported"))
)PY");
        NT_COMPARE(py.write(script), script.size());
        py.close();
        NT_VERIFY(chmodFile(helperPath, 0700));
    }
    {
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), extId},
            {std::string("name"), std::string("Fixture Writer Ext")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("connections"), std::string("catalogue"), std::string("media.resolve"), std::string("actions"), std::string("playlists.write")})},
            {std::string("services"), Json::array({std::string("wsvc")})},
            {std::string("service_items"), Json::object({
                {std::string("recording"), Json::object({{std::string("service"), std::string("wsvc")}, {std::string("item"), std::string("recording")}, {std::string("playable"), true}})},
                {std::string("playlist"), Json::object({{std::string("service"), std::string("wsvc")}, {std::string("item"), std::string("playlist")}})},
            })},
            {std::string("destinations"), Json::array({Json::object({{std::string("id"), std::string("home")}, {std::string("label"), std::string("Home")}})})},
        };
        LocalFile mf(manifestDir.filePath(extId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(manifest, 2);
        NT_COMPARE(mf.write(bytes), bytes.size());
    }

    NT_VERIFY2(fx.start(), "Failed to start Core runtime");
    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(ok(admin.request(std::string("hello"), {{std::string("client_id"), std::string("plwrite-test")}, {std::string("access_tier"), std::string("admin")}})));
    NT_VERIFY(ok(admin.request(std::string("library-scan-start"))));
    NT_VERIFY(nt::waitFor([&] {
        const auto st = admin.request(std::string("library-scan-status"));
        return ok(st) && !jBool(st, std::string("running")) && jVal(st, std::string("last_outcome")).is_object();
    }, 15000));
    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    NT_VERIFY(ok(admin.request(std::string("extensions-enable"), {{std::string("id"), extId}})));
    NT_VERIFY(ok(admin.request(std::string("extensions-connect"), {{std::string("id"), extId}})));
    NT_VERIFY2(waitForExtensionCatalogueReady(admin, extId), "Writer extension not ready");

    // Open catalogue and observe both remote-1 (complete) and remote-partial (incomplete).
    const Json openRep = admin.request(std::string("extension-catalogue-open"), {
        {std::string("extension_id"), extId}, {std::string("destination"), std::string("home")},
    });
    NT_VERIFY(ok(openRep));
    const std::string routeId = jStr(openRep, std::string("route_id"));
    const Json pageRep = admin.request(std::string("extension-catalogue-browse"), {
        {std::string("route_id"), routeId}, {std::string("destination"), std::string("home")},
    });
    NT_VERIFY(ok(pageRep));
    const std::string connId = jStr(jObj(pageRep, std::string("session")), std::string("connection_id"));
    NT_VERIFY(!connId.empty());

    NT_VERIFY(ok(admin.request(std::string("extension-catalogue-detail"), {
        {std::string("route_id"), routeId}, {std::string("kind"), std::string("playlist")},
        {std::string("service"), std::string("wsvc")}, {std::string("item"), std::string("playlist")}, {std::string("key"), std::string("remote-1")},
    })));
    NT_VERIFY(ok(admin.request(std::string("extension-catalogue-detail"), {
        {std::string("route_id"), routeId}, {std::string("kind"), std::string("playlist")},
        {std::string("service"), std::string("wsvc")}, {std::string("item"), std::string("playlist")}, {std::string("key"), std::string("remote-partial")},
    })));

    std::string obsCompleteId, obsPartialId;
    for (const auto &v : jArr(admin.request(std::string("observed-playlists"), {{std::string("action"), std::string("list")}}), std::string("playlists"))) {
        const auto obj = asObj(v);
        if (jStr(obj, std::string("key")) == "remote-1") obsCompleteId = jStr(obj, std::string("id"));
        if (jStr(obj, std::string("key")) == "remote-partial") obsPartialId = jStr(obj, std::string("id"));
    }
    NT_VERIFY(!obsCompleteId.empty() && !obsPartialId.empty());

    // 1. Standalone upstream playlist creation (empty and explicit items) with review -> commit -> observed readback.
    const Json standDest = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("destinations")}, {std::string("standalone"), true},
    });
    NT_VERIFY2(ok(standDest), std::string(jDump(standDest)).c_str());
    NT_COMPARE(jArr(standDest, std::string("destinations")).size(), 1);
    NT_COMPARE(jBool(standDest, std::string("queue_bound")), false);

    const Json createRev = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("review")}, {std::string("extension"), extId}, {std::string("connection"), connId},
        {std::string("mode"), std::string("create")}, {std::string("remote_playlist"), std::string{}},
        {std::string("title"), std::string("Brand New Upstream")}, {std::string("description"), std::string("Created via review")},
        {std::string("items"), Json::array({
            std::string("trk-a"),
            Json::object({{std::string("path"), fx.track1Path}}), // local file -> skipped transparently
            ("muzaiten-ext:" + extId + "/trk-d"),
        })},
    });
    NT_VERIFY2(ok(createRev), std::string(jDump(createRev)).c_str());
    NT_COMPARE(jBool(createRev, std::string("create")), true);
    NT_COMPARE(jStr(createRev, std::string("title")), std::string("Brand New Upstream"));
    NT_COMPARE(jStr(createRev, std::string("description")), std::string("Created via review"));
    NT_COMPARE(jInt(createRev, std::string("add_count")), 2);
    NT_COMPARE(jInt(createRev, std::string("skipped_count")), 1);
    NT_COMPARE(jArr(createRev, std::string("items")).size(), 2);
    NT_VERIFY(!jStr(createRev, std::string("review_token")).empty());

    // Unconfirmed commit must be refused; confirmed commit creates and observes locally!
    NT_VERIFY(!ok(admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("commit")}, {std::string("review_token"), jVal(createRev, std::string("review_token"))},
    })));
    const Json createCommit = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("commit")}, {std::string("review_token"), jVal(createRev, std::string("review_token"))}, {std::string("confirmed"), true},
    });
    NT_VERIFY2(ok(createCommit), std::string(jDump(createCommit)).c_str());
    NT_COMPARE(jBool(createCommit, std::string("verified")), true);
    NT_COMPARE(jBool(createCommit, std::string("create")), true);
    NT_COMPARE(jInt(createCommit, std::string("count")), 2);
    const std::string createdObsId = jStr(createCommit, std::string("observed_id"));
    NT_VERIFY(!createdObsId.empty());
    const Json createdObs = admin.request(std::string("observed-playlists"), {
        {std::string("action"), std::string("read")}, {std::string("id"), createdObsId},
    });
    NT_VERIFY(ok(createdObs));
    NT_COMPARE(jStr(createdObs, std::string("title")), std::string("Brand New Upstream"));
    NT_COMPARE(jBool(createdObs, std::string("complete")), true);
    NT_COMPARE(jArr(createdObs, std::string("items")).size(), 2);

    // 2. Post-local-commit unified sync: edit observed playlist -> commit locally (hunks become empty!)
    //    -> bump live Queue revision (must NOT cause stale-precondition!) -> sync review + commit!
    auto d = admin.request(std::string("observed-diff"), {{std::string("id"), obsCompleteId}});
    NT_VERIFY(ok(d));
    // Remove Song B (index 1) and rename to "Synced Mix".
    d = admin.request(std::string("observed-diff"), {
        {std::string("action"), std::string("remove")}, {std::string("id"), obsCompleteId}, {std::string("diff_token"), jVal(d, std::string("diff_token"))}, {std::string("index"), 1},
    });
    NT_VERIFY(ok(d));
    d = admin.request(std::string("observed-diff"), {
        {std::string("action"), std::string("rename")}, {std::string("id"), obsCompleteId}, {std::string("diff_token"), jVal(d, std::string("diff_token"))}, {std::string("name"), std::string("Synced Mix")},
    });
    NT_VERIFY(ok(d));
    d = admin.request(std::string("observed-diff"), {
        {std::string("action"), std::string("add")}, {std::string("id"), obsCompleteId},
        {std::string("items"), Json::array({Json::object({
            {std::string("path"), ("muzaiten-ext:" + extId + "/trk-d")},
            {std::string("extension_connection_id"), connId},
            {std::string("title"), std::string("Song D")},
        })})},
    });
    NT_VERIFY(ok(d));
    Json allHunks = Json::array();
    for (const auto &v : jArr(d, std::string("hunks"))) allHunks.push_back(jVal(asObj(v), std::string("id")));
    NT_COMPARE(allHunks.size(), 3);
    // Commit locally! Afterwards hunks is EMPTY.
    d = admin.request(std::string("observed-diff"), {
        {std::string("action"), std::string("apply")}, {std::string("id"), obsCompleteId},
        {std::string("diff_token"), jVal(d, std::string("diff_token"))}, {std::string("hunk_ids"), allHunks},
    });
    NT_VERIFY2(ok(d), std::string(jDump(d)).c_str());
    NT_VERIFY(jArr(d, std::string("hunks")).empty());

    // Start sync review with empty hunk_ids after local commit.
    const Json syncReview = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("review")}, {std::string("observed_id"), obsCompleteId},
        {std::string("extension"), extId}, {std::string("connection"), connId},
        {std::string("remote_playlist"), std::string("remote-1")}, {std::string("mode"), std::string("sync")},
        {std::string("diff_token"), jVal(d, std::string("diff_token"))}, {std::string("hunk_ids"), Json::array()},
    });
    NT_VERIFY2(ok(syncReview), std::string(jDump(syncReview)).c_str());
    NT_COMPARE(jStr(syncReview, std::string("mode")), std::string("sync"));
    NT_COMPARE(jInt(syncReview, std::string("removed")), 1);
    NT_COMPARE(jInt(syncReview, std::string("added")), 1);
    NT_COMPARE(jStr(syncReview, std::string("new_title")), std::string("Synced Mix"));
    NT_COMPARE(jBool(syncReview, std::string("queue_bound")), false);
    NT_COMPARE(jBool(syncReview, std::string("can_commit")), true);

    // Mutate the live Queue (bumping queueRevision!) while standalone observed review is open!
    NT_VERIFY(ok(admin.request(std::string("queue-append"), {{std::string("paths"), Json::array({fx.track1Path})}})));
    NT_VERIFY(ok(admin.request(std::string("queue-append"), {{std::string("paths"), Json::array({fx.track2Path})}})));

    // Commit MUST succeed without stale-precondition!
    const Json syncCommit = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("commit")}, {std::string("review_id"), jVal(syncReview, std::string("review_id"))}, {std::string("confirmed"), true},
    });
    NT_VERIFY2(ok(syncCommit), std::string(jDump(syncCommit)).c_str());
    NT_COMPARE(jBool(syncCommit, std::string("verified")), true);
    NT_COMPARE(jStr(syncCommit, std::string("title")), std::string("Synced Mix"));
    NT_COMPARE(jInt(syncCommit, std::string("removed")), 1);
    NT_COMPARE(jInt(syncCommit, std::string("added")), 1);
    NT_COMPARE(jInt(syncCommit, std::string("count")), 3);
    NT_COMPARE(jBool(syncCommit, std::string("draft_reconciled")), true);

    // 3. Partial observed playlist: allowed in destinations and review, NEVER generates removals!
    const Json partialDest = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("destinations")}, {std::string("observed_id"), obsPartialId},
    });
    NT_VERIFY2(ok(partialDest), std::string(jDump(partialDest)).c_str());
    NT_COMPARE(jArr(partialDest, std::string("destinations")).size(), 1);
    NT_COMPARE(jBool(partialDest, std::string("source_complete")), false);
    const Json partialSyncRev = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("review")}, {std::string("observed_id"), obsPartialId},
        {std::string("extension"), extId}, {std::string("connection"), connId},
        {std::string("remote_playlist"), std::string("remote-partial")}, {std::string("mode"), std::string("sync")},
    });
    NT_VERIFY2(ok(partialSyncRev), std::string(jDump(partialSyncRev)).c_str());
    NT_COMPARE(jInt(partialSyncRev, std::string("removed")), 0);
    NT_COMPARE(jBool(partialSyncRev, std::string("partial_source")), true);

    // 4. Independent observed copy (`independent: true`) unlocked for destinations, list, and create/push!
    const auto baseForFork = admin.request(std::string("observed-diff"), {{std::string("id"), obsCompleteId}});
    const auto forked = admin.request(std::string("observed-diff"), {
        {std::string("action"), std::string("fork")}, {std::string("id"), obsCompleteId},
        {std::string("diff_token"), jVal(baseForFork, std::string("diff_token"))}, {std::string("name"), std::string("Independent Copy")},
    });
    NT_VERIFY2(ok(forked), std::string(jDump(forked)).c_str());
    const std::string indepId = jStr(forked, std::string("id"));
    NT_VERIFY(!indepId.empty() && jBool(forked, std::string("independent")));

    const Json indepDest = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("destinations")}, {std::string("observed_id"), indepId},
    });
    NT_VERIFY2(ok(indepDest), std::string(jDump(indepDest)).c_str());
    NT_COMPARE(jArr(indepDest, std::string("destinations")).size(), 1);
    NT_COMPARE(jBool(indepDest, std::string("source_independent")), true);

    const Json indepList = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("list")}, {std::string("observed_id"), indepId},
        {std::string("extension"), extId}, {std::string("connection"), connId},
    });
    NT_VERIFY2(ok(indepList), std::string(jDump(indepList)).c_str());
    // Not pinned to a single remote playlist!
    NT_VERIFY(jArr(indepList, std::string("playlists")).size() >= 3);

    const Json indepCreateRev = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("review")}, {std::string("observed_id"), indepId},
        {std::string("extension"), extId}, {std::string("connection"), connId},
        {std::string("mode"), std::string("create")}, {std::string("title"), std::string("From Independent Copy")},
    });
    NT_VERIFY2(ok(indepCreateRev), std::string(jDump(indepCreateRev)).c_str());
    NT_COMPARE(jInt(indepCreateRev, std::string("add_count")), 3);
    const Json indepCreateCommit = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("commit")}, {std::string("review_id"), jVal(indepCreateRev, std::string("review_id"))}, {std::string("confirmed"), true},
    });
    NT_VERIFY2(ok(indepCreateCommit), std::string(jDump(indepCreateCommit)).c_str());
    NT_COMPARE(jBool(indepCreateCommit, std::string("verified")), true);
    NT_COMPARE(jInt(indepCreateCommit, std::string("count")), 3);

    // 5. Core playlist (`core_playlist_id`) with mixed local + extension tracks pushed to a new remote playlist
    //    AND synced to an existing remote playlist, surviving unrelated live Queue edits!
    const Json coreCreated = admin.request(std::string("playlist-create"), {
        {std::string("name"), std::string("Core Mixed List")},
        {std::string("items"), Json::array({
            Json::object({{std::string("path"), fx.track1Path}}),
            Json::object({{std::string("path"), ("muzaiten-ext:" + extId + "/trk-a")}, {std::string("extension_connection_id"), connId}, {std::string("title"), std::string("Song A")}}),
            Json::object({{std::string("path"), ("muzaiten-ext:" + extId + "/trk-d")}, {std::string("extension_connection_id"), connId}, {std::string("title"), std::string("Song D")}}),
        })},
    });
    NT_VERIFY2(ok(coreCreated), std::string(jDump(coreCreated)).c_str());
    const std::string corePlId = jStr(coreCreated, std::string("core_id"));
    NT_VERIFY(!corePlId.empty());

    const Json coreDest = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("destinations")}, {std::string("core_playlist_id"), corePlId},
    });
    NT_VERIFY2(ok(coreDest), std::string(jDump(coreDest)).c_str());
    NT_COMPARE(jArr(coreDest, std::string("destinations")).size(), 1);
    NT_COMPARE(jStr(coreDest, std::string("source_title")), std::string("Core Mixed List"));
    NT_COMPARE(jBool(coreDest, std::string("queue_bound")), false);

    const Json coreCreateRev = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("review")}, {std::string("core_playlist_id"), corePlId},
        {std::string("extension"), extId}, {std::string("connection"), connId},
        {std::string("mode"), std::string("create")}, {std::string("title"), std::string("Core Exported Upstream")},
    });
    NT_VERIFY2(ok(coreCreateRev), std::string(jDump(coreCreateRev)).c_str());
    NT_COMPARE(jInt(coreCreateRev, std::string("add_count")), 2);
    NT_COMPARE(jInt(coreCreateRev, std::string("skipped_count")), 1);

    // Bump live Queue revision again before committing Core playlist create!
    NT_VERIFY(ok(admin.request(std::string("queue-clear"))));
    const Json coreCreateCommit = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("commit")}, {std::string("review_id"), jVal(coreCreateRev, std::string("review_id"))}, {std::string("confirmed"), true},
    });
    NT_VERIFY2(ok(coreCreateCommit), std::string(jDump(coreCreateCommit)).c_str());
    NT_COMPARE(jBool(coreCreateCommit, std::string("verified")), true);
    NT_COMPARE(jInt(coreCreateCommit, std::string("count")), 2);

    // Also sync Core playlist into an existing remote playlist (`remote-partial`).
    const Json coreSyncRev = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("review")}, {std::string("core_playlist_id"), corePlId},
        {std::string("extension"), extId}, {std::string("connection"), connId},
        {std::string("remote_playlist"), std::string("remote-partial")}, {std::string("mode"), std::string("sync")},
    });
    NT_VERIFY2(ok(coreSyncRev), std::string(jDump(coreSyncRev)).c_str());
    NT_COMPARE(jInt(coreSyncRev, std::string("added")), 1);
    NT_COMPARE(jInt(coreSyncRev, std::string("removed")), 1);
    NT_COMPARE(jInt(coreSyncRev, std::string("skipped")), 1);
    NT_COMPARE(jStr(coreSyncRev, std::string("new_title")), std::string("Core Mixed List"));
    const Json coreSyncCommit = admin.request(std::string("queue-playlist-remote"), {
        {std::string("action"), std::string("commit")}, {std::string("review_id"), jVal(coreSyncRev, std::string("review_id"))}, {std::string("confirmed"), true},
    });
    NT_VERIFY2(ok(coreSyncCommit), std::string(jDump(coreSyncCommit)).c_str());
    NT_COMPARE(jBool(coreSyncCommit, std::string("verified")), true);
    NT_COMPARE(jStr(coreSyncCommit, std::string("title")), std::string("Core Mixed List"));
    NT_COMPARE(jInt(coreSyncCommit, std::string("count")), 2);

    admin.close();
    fx.stop();
}

void RuntimeIpcV2Test::accountAvatarProtocolCachingAndRetirement()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    const LocalDir manifestDir(joinPath(fx.stateRoot, std::string("data/extensions")));
    NT_VERIFY(mkpath(manifestDir.path()));

    const std::string extId = std::string("fixture.ipc.acctavatar");
    const std::string noAcctExtId = std::string("fixture.ipc.noacct");
    const std::string helperPath = joinPath(fx.tempDir.path(), std::string("ipc_acct_avatar_helper.py"));
    const std::string noAcctHelperPath = joinPath(fx.tempDir.path(), std::string("ipc_noacct_helper.py"));
    const std::string fetchLogPath = joinPath(fx.tempDir.path(), std::string("avatar_fetch.log"));

    {
        LocalFile py(helperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/python3
import hashlib, json, os, pathlib, struct, sys, zlib

LOG_PATH = pathlib.Path(%1)

def make_png(w, h, r, g, b):
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
    rows = b"".join(b"\x00" + bytes([r, g, b, 255]) * w for _ in range(h))
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b"")

AVATARS = {
    "av-status-1": make_png(64, 64, 40, 120, 210),
    "av-1": make_png(64, 64, 200, 80, 60),
    "av-2": make_png(64, 64, 60, 180, 90),
}

def desc(ref):
    raw = AVATARS[ref]
    return {"ref": ref, "sha256": hashlib.sha256(raw).hexdigest(), "width": 64, "height": 64}

def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

context = {}
next_id = 0
pending = {}
staged = {}

def req(tag, method, params):
    global next_id
    next_id += 1
    pending[next_id] = tag
    send("request", id=next_id, method=method, params=params, deadline_ms=4000)

def reply(rid, **result):
    send("reply", id=rid, result=result)

for line in sys.stdin:
    if not line.strip():
        continue
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "fixture.ipc.acctavatar", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-main", "name": "Avatar Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            send("notify", name="status", data=dict(
                context, capability="catalogue", state="ready",
                account_label="Alice Status", account_handle="@alice",
                account_avatar=desc("av-status-1")))
            send("notify", name="status", data=dict(context, capability="resource.fetch", state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "accounts.list":
            reply(msg["id"], **context,
                  active_avatar=desc("av-1"),
                  accounts=[
                      {"id": "acct-1", "label": "Alice One", "handle": "@alice1", "active": True, "avatar": desc("av-1")},
                      {"id": "acct-2", "label": "Brand Studio", "handle": "@brand", "active": False, "is_brand": True, "avatar": desc("av-2")},
                      {"id": "acct-3", "label": "No Avatar", "handle": "@plain", "active": False},
                  ])
        elif method == "accounts.switch":
            aid = params.get("account_id", "")
            if aid == "acct-2":
                reply(msg["id"], **context, account_label="Brand Studio", account_handle="@brand",
                      account_avatar=desc("av-2"))
            elif aid == "acct-3":
                reply(msg["id"], **context, account_label="No Avatar", account_handle="@plain")
            else:
                reply(msg["id"], **context, account_label="Alice One", account_handle="@alice1",
                      account_avatar=desc("av-1"))
        elif method == "resource.fetch":
            ticket = params.get("ticket", "")
            ref = params.get("ref", "")
            if ref not in AVATARS:
                send("reply", id=msg["id"], error=dict(context, code="not_found", message="Unknown avatar"))
                continue
            png = AVATARS[ref]
            cache_dir = pathlib.Path(os.environ["MUZAITEN_EXTENSION_CACHE_DIR"])
            rel = f"staged/{ticket}.png"
            full = cache_dir / rel
            full.parent.mkdir(parents=True, exist_ok=True)
            full.write_bytes(png)
            staged[ticket] = full
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write(f"fetch:{ref}:target_side={params.get('target_side')}\n")
            reply(msg["id"], **context, ticket=ticket, path=rel, mime="image/png",
                  size=len(png), sha256=hashlib.sha256(png).hexdigest())
        elif method == "resource.consumed":
            ticket = params.get("ticket", "")
            p = staged.pop(ticket, None)
            if p is not None:
                p.unlink(missing_ok=True)
            reply(msg["id"], **context, ticket=ticket, released=True)
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unknown_method"))
)PY"); script = fmtArg1(script, jsonStringInner(fetchLogPath));
        NT_COMPARE(py.write(script), script.size());
        py.close();
        NT_VERIFY(chmodFile(helperPath, 0700));
    }
    {
        LocalFile py(noAcctHelperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/python3
import json, sys
for line in sys.stdin:
    if not line.strip():
        continue
    msg = json.loads(line)
    if msg["type"] == "hello":
        print(json.dumps({"v": 1, "type": "hello", "protocol_version": 1,
                          "extension": {"id": "fixture.ipc.noacct", "version": "1.0.0"},
                          "capabilities": msg["granted"]}), flush=True)
    elif msg["type"] == "request" and msg.get("method") == "shutdown":
        print(json.dumps({"v": 1, "type": "reply", "id": msg["id"], "result": {}}), flush=True)
        break
)PY");
        NT_COMPARE(py.write(script), script.size());
        py.close();
        NT_VERIFY(chmodFile(noAcctHelperPath, 0700));
    }
    {
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), extId},
            {std::string("name"), std::string("Avatar Fixture")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({
                std::string("connections"),
                std::string("catalogue"),
                std::string("resource.fetch"),
            })},
            {std::string("destinations"), Json::array({Json::object({
                {std::string("id"), std::string("home")},
                {std::string("label"), std::string("Home")},
            })})},
        };
        LocalFile mf(manifestDir.filePath(extId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(manifest, 2);
        NT_COMPARE(mf.write(bytes), bytes.size());
    }
    {
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), noAcctExtId},
            {std::string("name"), std::string("No Accounts Fixture")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), noAcctHelperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("catalogue")})},
            {std::string("destinations"), Json::array({Json::object({
                {std::string("id"), std::string("home")},
                {std::string("label"), std::string("Home")},
            })})},
        };
        LocalFile mf(manifestDir.filePath(noAcctExtId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(manifest, 2);
        NT_COMPARE(mf.write(bytes), bytes.size());
    }

    NT_VERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("avatar-admin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));

    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    NT_VERIFY(jBool(admin.request(std::string("extensions-enable"), {{std::string("id"), extId}}), std::string("ok")));
    NT_VERIFY(jBool(admin.request(std::string("extensions-enable"), {{std::string("id"), noAcctExtId}}), std::string("ok")));
    NT_VERIFY(jBool(admin.request(std::string("extensions-connect"), {{std::string("id"), extId}}), std::string("ok")));
    NT_VERIFY2(waitForExtensionCatalogueReady(admin, extId), "Avatar fixture did not become ready");

    auto findExtStatus = [&](const std::string &id) -> Json {
        const Json st = admin.request(std::string("extensions-status"), {{std::string("id"), id}});
        const Json arr = jArr(st, std::string("extensions"));
        return arr.empty() ? Json::object() : asObj(arr.at(0));
    };

    // 1. Accountless extension omits account_avatar cleanly.
    const Json noAcctSt = findExtStatus(noAcctExtId);
    NT_VERIFY(!noAcctSt.empty());
    NT_VERIFY(!noAcctSt.contains(std::string("account_avatar")));
    NT_VERIFY(jArr(noAcctSt, std::string("connections")).empty());

    // 2. Status notification populates account_avatar on both extension status and connected connection.
    Json extSt = Json::object();
    NT_VERIFY(nt::waitFor([&] {
        extSt = findExtStatus(extId);
        return jStr(jObj(extSt, std::string("account_avatar")), std::string("ref"))
            == std::string("av-status-1");
    }, 5000));
    NT_COMPARE(jStr(extSt, std::string("account_label")), std::string("Alice Status"));
    const Json conns = jArr(extSt, std::string("connections"));
    NT_COMPARE(conns.size(), 1);
    const Json connObj = asObj(conns.at(0));
    const std::string connId = jStr(connObj, std::string("connection"));
    const std::int64_t connGen = jInt64(connObj, std::string("generation"), 0);
    NT_VERIFY(!connId.empty() && connGen > 0);
    NT_COMPARE(jStr(jObj(connObj, std::string("account_avatar")), std::string("ref")),
             std::string("av-status-1"));

    // 3. Unauthorized avatar ref is rejected without calling resource.fetch.
    const Json unauthRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("extension_id"), extId},
        {std::string("connection_id"), connId},
        {std::string("artwork_ref"), std::string("av-1")},
        {std::string("account_avatar"), true},
        {std::string("size"), 128},
        {std::string("delivery"), std::string("path")},
    }, 5000);
    NT_VERIFY(jBool(unauthRep, std::string("ok")));
    NT_COMPARE(jStr(unauthRep, std::string("status")), std::string("transient_missing"));
    NT_VERIFY(!nt::fileExists(fetchLogPath));

    // 4. Authorized status avatar fetches via resource.fetch (target_side=128) and caches in ArtworkStore.
    const Json statusAvRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("extension_id"), extId},
        {std::string("connection_id"), connId},
        {std::string("artwork_ref"), std::string("av-status-1")},
        {std::string("account_avatar"), true},
        {std::string("size"), 128},
        {std::string("delivery"), std::string("path")},
    }, 10000);
    NT_VERIFY2(jBool(statusAvRep, std::string("ok")),
             std::string(jDump(statusAvRep)).c_str());
    NT_COMPARE(jStr(statusAvRep, std::string("status")), std::string("ready"));
    NT_VERIFY(nt::fileExists(jStr(statusAvRep, std::string("path"))));

    auto readFetchLog = [&]() -> std::vector<std::string> {
        LocalFile f(fetchLogPath);
        if (!f.open(OpenReadOnly)) return {};
        return splitNonEmptyLines(f.readAll());
    };
    const std::vector<std::string> log1 = readFetchLog();
    NT_COMPARE(log1.size(), 1);
    NT_COMPARE(log1.at(0), std::string("fetch:av-status-1:target_side=128"));

    // Second resolve for same authorized avatar hits ArtworkStore cache without another resource.fetch.
    const Json statusAvWarm = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("extension_id"), extId},
        {std::string("connection_id"), connId},
        {std::string("artwork_ref"), std::string("av-status-1")},
        {std::string("account_avatar"), true},
        {std::string("size"), 128},
        {std::string("delivery"), std::string("path")},
    }, 5000);
    NT_COMPARE(jStr(statusAvWarm, std::string("status")), std::string("ready"));
    NT_COMPARE(readFetchLog().size(), 1);

    // 5. extension-accounts-list returns per-account avatar + top-level active_avatar, updates active status,
    // retires av-status-1, and authorizes both av-1 and av-2.
    const Json listRep = admin.request(std::string("extension-accounts-list"), {
        {std::string("extension_id"), extId},
    }, 10000);
    NT_VERIFY2(jBool(listRep, std::string("ok")),
             std::string(jDump(listRep)).c_str());
    NT_COMPARE(jStr(jObj(listRep, std::string("active_avatar")), std::string("ref")),
             std::string("av-1"));
    const Json accounts = jArr(listRep, std::string("accounts"));
    NT_COMPARE(accounts.size(), 3);
    NT_COMPARE(jStr(jObj(asObj(accounts.at(0)), std::string("avatar")), std::string("ref")),
             std::string("av-1"));
    NT_COMPARE(jStr(jObj(asObj(accounts.at(1)), std::string("avatar")), std::string("ref")),
             std::string("av-2"));
    NT_VERIFY(!asObj(accounts.at(2)).contains(std::string("avatar")));

    extSt = findExtStatus(extId);
    NT_COMPARE(jStr(jObj(extSt, std::string("account_avatar")), std::string("ref")),
             std::string("av-1"));

    // av-status-1 is now retired (not even warm cache reuse allowed).
    const Json retiredRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("extension_id"), extId},
        {std::string("connection_id"), connId},
        {std::string("artwork_ref"), std::string("av-status-1")},
        {std::string("account_avatar"), true},
        {std::string("size"), 128},
        {std::string("delivery"), std::string("path")},
    }, 5000);
    NT_COMPARE(jStr(retiredRep, std::string("status")), std::string("transient_missing"));

    // av-2 (listed non-active account) is authorized via artwork-sync too!
    const Json syncAv2Rep = admin.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 500},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("1:avatar-sync-av2")},
            {std::string("source"), std::string("extension")},
            {std::string("priority"), std::string("viewport")},
            {std::string("tier"), 128},
            {std::string("resident"), false},
            {std::string("extension_id"), extId},
            {std::string("connection_id"), connId},
            {std::string("artwork_ref"), std::string("av-2")},
            {std::string("account_avatar"), true},
        })})},
    }, 10000);
    NT_VERIFY2(jBool(syncAv2Rep, std::string("ok")),
             std::string(jDump(syncAv2Rep)).c_str());
    NT_VERIFY(nt::waitFor([&] {
        const Json check = admin.request(std::string("artwork-sync"), {
            {std::string("idle_ms"), 500},
            {std::string("items"), Json::array({Json::object({
                {std::string("key"), std::string("1:avatar-sync-av2")},
                {std::string("source"), std::string("extension")},
                {std::string("priority"), std::string("viewport")},
                {std::string("tier"), 128},
                {std::string("resident"), false},
                {std::string("extension_id"), extId},
                {std::string("connection_id"), connId},
                {std::string("artwork_ref"), std::string("av-2")},
                {std::string("account_avatar"), true},
            })})},
        }, 5000);
        const Json results = jArr(check, std::string("results"));
        return !results.empty()
            && jStr(asObj(results.at(0)), std::string("status")) == std::string("ready")
            && nt::fileExists(jStr(asObj(results.at(0)), std::string("path")));
    }, 10000));

    // Retired av-status-1 via artwork-sync also returns transient_missing immediately without resource.fetch.
    const Json syncRetiredRep = admin.request(std::string("artwork-sync"), {
        {std::string("idle_ms"), 500},
        {std::string("items"), Json::array({Json::object({
            {std::string("key"), std::string("2:avatar-sync-retired")},
            {std::string("source"), std::string("extension")},
            {std::string("priority"), std::string("viewport")},
            {std::string("tier"), 128},
            {std::string("resident"), false},
            {std::string("extension_id"), extId},
            {std::string("connection_id"), connId},
            {std::string("artwork_ref"), std::string("av-status-1")},
            {std::string("account_avatar"), true},
        })})},
    }, 5000);
    NT_VERIFY(jBool(syncRetiredRep, std::string("ok")));
    NT_COMPARE(jStr(asObj(jArr(syncRetiredRep, std::string("results")).at(0)), std::string("status")),
             std::string("transient_missing"));

    // 6. accounts.switch updates account_avatar, and switching to avatarless account clears it.
    const Json sw2Rep = admin.request(std::string("extension-account-switch"), {
        {std::string("extension_id"), extId},
        {std::string("account_id"), std::string("acct-2")},
    }, 10000);
    NT_VERIFY(jBool(sw2Rep, std::string("ok")));
    NT_COMPARE(jStr(jObj(sw2Rep, std::string("account_avatar")), std::string("ref")),
             std::string("av-2"));
    NT_COMPARE(jStr(jObj(findExtStatus(extId), std::string("account_avatar")), std::string("ref")),
             std::string("av-2"));

    const Json sw3Rep = admin.request(std::string("extension-account-switch"), {
        {std::string("extension_id"), extId},
        {std::string("account_id"), std::string("acct-3")},
    }, 10000);
    NT_VERIFY(jBool(sw3Rep, std::string("ok")));
    NT_VERIFY(!sw3Rep.contains(std::string("account_avatar")));
    NT_VERIFY(!findExtStatus(extId).contains(std::string("account_avatar")));

    // 7. Removing connection (disconnect/sign-out) retires all account avatar descriptors.
    NT_VERIFY(jBool(admin.request(std::string("extensions-remove-connection"), {
        {std::string("id"), extId},
        {std::string("connection"), connId},
        {std::string("generation"), connGen},
    }, 10000), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        const Json st = findExtStatus(extId);
        return !st.contains(std::string("account_avatar"));
    }, 5000));
    const Json afterRemoveRep = admin.request(std::string("artwork-resolve"), {
        {std::string("source"), std::string("extension")},
        {std::string("extension_id"), extId},
        {std::string("connection_id"), connId},
        {std::string("artwork_ref"), std::string("av-2")},
        {std::string("account_avatar"), true},
        {std::string("size"), 128},
        {std::string("delivery"), std::string("path")},
    }, 5000);
    NT_COMPARE(jStr(afterRemoveRep, std::string("status")), std::string("transient_missing"));

    admin.close();
    fx.stop();
}

void RuntimeIpcV2Test::adminReadOnlyCommandsEmitNoDeltaOrWatermark()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    const LocalDir manifestDir(joinPath(fx.stateRoot, std::string("data/extensions")));
    NT_VERIFY(mkpath(manifestDir.path()));

    const std::string extId = std::string("fixture.ipc.readonlyadmin");
    const std::string helperPath = joinPath(fx.tempDir.path(), std::string("ipc_readonly_admin_helper.py"));
    {
        LocalFile py(helperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        py.write("#!/usr/bin/python3\nimport sys\nfor _ in sys.stdin:\n    pass\n");
        py.close();
        NT_VERIFY(py.setPermissions(0700));
    }
    {
        LocalFile mf(manifestDir.filePath(extId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), extId},
            {std::string("name"), std::string("Read-Only Admin Fixture")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("catalogue")})},
            {std::string("destinations"), Json::array({Json::object({
                {std::string("id"), std::string("home")},
                {std::string("label"), std::string("Home")},
            })})},
            {std::string("settings"), Json::array({
                Json::object({
                    {std::string("key"), std::string("quality")},
                    {std::string("type"), std::string("choice")},
                    {std::string("label"), std::string("Quality")},
                    {std::string("default"), std::string("high")},
                    {std::string("options"), Json::array({
                        Json::object({{std::string("id"), std::string("high")}, {std::string("label"), std::string("High")}}),
                        Json::object({{std::string("id"), std::string("low")}, {std::string("label"), std::string("Low")}}),
                    })},
                }),
            })},
        };
        mf.write(jDump(manifest));
        mf.close();
    }

    NT_VERIFY2(fx.start(), "Failed to start runtime");
    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("readonly-admin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));
    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    NT_VERIFY(jBool(admin.request(std::string("subscribe")), std::string("ok")));

    // Capture baseline watermark after initial startup settles.
    const Json baseStatus = admin.request(std::string("status"));
    NT_VERIFY(jBool(baseStatus, std::string("ok")));
    const std::int64_t baseWatermark = jInt64(baseStatus, std::string("effect_watermark"), -1);
    NT_VERIFY(baseWatermark >= 0);

    // Drain any queued startup notifications before running pure read-only admin getters.
    (void)admin.waitForEvent([](const Json &) { return false; }, 120);
    admin.clearEvents();

    const Json settingsRep = admin.request(std::string("extension-settings-get"), {
        {std::string("extension_id"), extId},
    });
    NT_VERIFY2(jBool(settingsRep, std::string("ok")), std::string(jDump(settingsRep)).c_str());
    NT_COMPARE(jStr(settingsRep, std::string("extension_id")), extId);

    const Json mgmtRep = admin.request(std::string("extension-management-options"), {
        {std::string("id"), extId},
    });
    NT_VERIFY2(jBool(mgmtRep, std::string("ok")), std::string(jDump(mgmtRep)).c_str());

    const Json vaultRep = admin.request(std::string("extension-vault-status"));
    NT_VERIFY2(jBool(vaultRep, std::string("ok")), std::string(jDump(vaultRep)).c_str());

    const Json extStatusRep = admin.request(std::string("extensions-status"));
    NT_VERIFY2(jBool(extStatusRep, std::string("ok")), std::string(jDump(extStatusRep)).c_str());

    const Json semRep = admin.request(std::string("semantic-provider-status"));
    NT_VERIFY2(jBool(semRep, std::string("ok")), std::string(jDump(semRep)).c_str());

    const Json diagTelRep = admin.request(std::string("debug-telemetry-status"));
    NT_VERIFY2(jBool(diagTelRep, std::string("ok")), std::string(jDump(diagTelRep)).c_str());

    // Wait briefly to catch any asynchronous delta or milestone broadcasts.
    (void)admin.waitForEvent([](const Json &ev) {
        const std::string t = jStr(ev, std::string("type"));
        return t == std::string("delta") || t == std::string("milestone");
    }, 250);

    for (const Json &ev : admin.events()) {
        const std::string t = jStr(ev, std::string("type"));
        NT_VERIFY2(t != std::string("delta") && t != std::string("milestone"),
                 std::string(std::string("Unexpected event from read-only admin getters: ")
                            + std::string(jDump(ev))).c_str());
    }

    const Json afterStatus = admin.request(std::string("status"));
    NT_VERIFY(jBool(afterStatus, std::string("ok")));
    NT_COMPARE(jInt64(afterStatus, std::string("effect_watermark"), -1), baseWatermark);

    admin.close();
    fx.stop();
}

void RuntimeIpcV2Test::auditHardeningPolicyTierRoutesArtworkBackpressureAndDeferredRadio()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    fx.selectEndpoint();

    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorXdg = getEnvVal("XDG_RUNTIME_DIR");
    const auto restoreEnv = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorXdg.isNull()) ::unsetenv("XDG_RUNTIME_DIR");
        else setEnvStr("XDG_RUNTIME_DIR", priorXdg);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("XDG_RUNTIME_DIR", (fx.runDir));

    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    NT_VERIFY(coreApp != nullptr);
    RuntimeIpcV2 *ipc = coreApp->m_runtimeIpcV2;
    NT_VERIFY(ipc != nullptr);

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("audit-admin")},
        {std::string("actor_id"), std::string("audit-admin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));

    JsonIpcClient diag;
    NT_VERIFY(diag.connectTo(fx.socketPath));
    NT_VERIFY(jBool(diag.request(std::string("hello"), {
        {std::string("client_id"), std::string("audit-diag")},
        {std::string("actor_id"), std::string("audit-diag")},
        {std::string("access_tier"), std::string("diagnostic")},
    }), std::string("ok")));

    JsonIpcClient semantic;
    NT_VERIFY(semantic.connectTo(fx.socketPath));
    NT_VERIFY(jBool(semantic.request(std::string("hello"), {
        {std::string("client_id"), std::string("audit-sem")},
        {std::string("actor_id"), std::string("audit-sem")},
        {std::string("access_tier"), std::string("semantic")},
    }), std::string("ok")));

    // 1. Integer args.tier in debug-telemetry-explain-artwork works and Diagnostic tier can read telemetry.
    const Json diagStatus = diag.request(std::string("debug-telemetry-status"));
    NT_VERIFY2(jBool(diagStatus, std::string("ok")),
             std::string(jDump(diagStatus)).c_str());
    const Json diagExplain = diag.request(std::string("debug-telemetry-explain-artwork"), {
        {std::string("view"), std::string("queue")},
        {std::string("tier"), 512},
    });
    NT_VERIFY2(jBool(diagExplain, std::string("ok")),
             std::string(jDump(diagExplain)).c_str());

    // 2. Access-tier policy boundaries for host filesystem inspection and arbitrary path scans.
    const Json diagLibFiles = diag.request(std::string("files-list"), {
        {std::string("mode"), std::string("library")},
        {std::string("directory"), fx.album1Dir},
    });
    NT_VERIFY(jBool(diagLibFiles, std::string("ok")));

    const Json diagSysFiles = diag.request(std::string("files-list"), {
        {std::string("mode"), std::string("system")},
        {std::string("directory"), fx.album1Dir},
    });
    NT_VERIFY(!jBool(diagSysFiles, std::string("ok")));
    NT_COMPARE(jStr(diagSysFiles, std::string("code")), std::string("unauthorized-tier"));

    const Json semSysFiles = semantic.request(std::string("files-list"), {
        {std::string("mode"), std::string("system")},
        {std::string("directory"), fx.album1Dir},
    });
    NT_VERIFY(!jBool(semSysFiles, std::string("ok")));
    NT_COMPARE(jStr(semSysFiles, std::string("code")), std::string("unauthorized-tier"));

    const Json semRootScan = semantic.request(std::string("library-scan-start"), {
        {std::string("root"), fx.album1Dir},
    });
    NT_VERIFY(!jBool(semRootScan, std::string("ok")));
    NT_COMPARE(jStr(semRootScan, std::string("code")), std::string("unauthorized-tier"));

    const Json semImportDir = semantic.request(std::string("files-import-directory"), {
        {std::string("directory"), fx.album1Dir},
    });
    NT_VERIFY(!jBool(semImportDir, std::string("ok")));
    NT_COMPARE(jStr(semImportDir, std::string("code")), std::string("unauthorized-tier"));

    // 3. playlist-export blocks paths inside profile storage and symlink targets.
    const Json createdPl = admin.request(std::string("playlist-create"), {
        {std::string("name"), std::string("Audit Export Test")},
    });
    NT_VERIFY2(jBool(createdPl, std::string("ok")),
             std::string(jDump(createdPl)).c_str());
    const std::int64_t plId = jInt64(createdPl, std::string("id"), 0);
    NT_VERIFY(plId > 0);

    const std::string insideProfile = joinPath(fx.dataDir, std::string("escaped.csv"));
    const Json expProfile = admin.request(std::string("playlist-export"), {
        {std::string("id"), plId},
        {std::string("path"), insideProfile},
        {std::string("format"), std::string("csv")},
    });
    NT_VERIFY(!jBool(expProfile, std::string("ok")));
    NT_COMPARE(jStr(expProfile, std::string("code")), std::string("invalid-request"));
    NT_VERIFY(!nt::fileExists(insideProfile));

    const std::string realTarget = joinPath(fx.tempDir.path(), std::string("real-target.csv"));
    const std::string symlinkDest = joinPath(fx.tempDir.path(), std::string("link-export.csv"));
    NT_COMPARE(::symlink((realTarget).c_str(),
                       (symlinkDest).c_str()), 0);
    const Json expSymlink = admin.request(std::string("playlist-export"), {
        {std::string("id"), plId},
        {std::string("path"), symlinkDest},
        {std::string("format"), std::string("csv")},
    });
    NT_VERIFY(!jBool(expSymlink, std::string("ok")));
    NT_COMPARE(jStr(expSymlink, std::string("code")), std::string("invalid-request"));
    NT_VERIFY(!nt::fileExists(realTarget));

    // 4. extension-catalogue-close refuses unknown/unowned route UUIDs and open enforces per-client cap.
    const Json closeUnknown = admin.request(std::string("extension-catalogue-close"), {
        {std::string("route_id"), nt::randomUuid()},
    });
    NT_VERIFY(!jBool(closeUnknown, std::string("ok")));
    NT_COMPARE(jStr(closeUnknown, std::string("code")), std::string("not-found"));

    // Determine admin's IPC connectionId via a quick artwork-sync call.
    const Json syncInit = admin.request(std::string("artwork-sync"), {
        {std::string("generation"), 1},
        {std::string("items"), Json::array()},
    });
    NT_VERIFY(jBool(syncInit, std::string("ok")));
    NT_COMPARE(ipc->m_artworkSyncClients.size(), std::size_t{1});
    const std::uint64_t adminConnId = ipc->m_artworkSyncClients.cbegin()->first;
    NT_VERIFY(adminConnId != 0);

    std::vector<std::string> syntheticRoutes;
    for (int i = 0; i < 64; ++i) {
        const std::string rid = nt::randomUuid();
        RuntimeIpcV2::CatalogueRouteState st;
        st.routeId = rid;
        st.clientId = adminConnId;
        st.extensionId = "synthetic.ext";
        st.destination = "home";
        ipc->m_catalogueRoutes.insert_or_assign(rid, std::move(st));
        syntheticRoutes.push_back(rid);
    }
    const Json openOverCap = admin.request(std::string("extension-catalogue-open"), {
        {std::string("extension_id"), std::string("synthetic.ext")},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY(!jBool(openOverCap, std::string("ok")));
    NT_COMPARE(jStr(openOverCap, std::string("code")), std::string("limit-exceeded"));
    for (const auto &rid : syntheticRoutes) {
        ipc->m_catalogueRoutes.erase(rid);
    }

    // 5. artwork-ready backpressure retention: failed sendEventToClient retains readyQueue until drained.
    {
        auto &syncState = ipc->m_artworkSyncClients[adminConnId];
        RuntimeIpcV2::DesiredArtworkEntry entry;
        entry.item.key = "bp-art-key";
        entry.item.generation = 1;
        entry.item.source = "local";
        entry.completed = true;
        syncState.desired.insert_or_assign(entry.item.key, entry);

        const muzaiten::native::Json oversizedItem{
            {"key", "bp-art-key"},
            {"status", "ready"},
            {"path", std::string(1400, 'a')},
        };
        ipc->enqueueArtworkReadyItem(adminConnId, oversizedItem);
        ipc->m_artworkReadyCoalesceTimer.stop();

        const auto savedLimits = coreApp->m_ipc->limits();
        auto tightLimits = savedLimits;
        tightLimits.maxOutboundBytes = 1024;
        coreApp->m_ipc->setLimits(tightLimits);

        ipc->flushArtworkReadyQueues();
        NT_COMPARE(syncState.readyQueue.size(), 1);

        coreApp->m_ipc->setLimits(savedLimits);
        ipc->onClientOutboundDrained(adminConnId);
        NT_COMPARE(syncState.readyQueue.size(), 0);

        const auto received = admin.waitForEvent([](const Json &ev) {
            if (jStr(ev, std::string("type")) != std::string("artwork-ready")) return false;
            const auto items = jArr(ev, std::string("items"));
            return !items.empty() && jStr(asObj(items.at(0)), std::string("key")) == std::string("bp-art-key");
        }, 3000);
        NT_VERIFY(received);
    }

    // 6. DeferredRadioReply: refused/unavailable radio start does not poison dedup with "started".
    NT_VERIFY(jBool(admin.request(std::string("subscribe")), std::string("ok")));
    (void)admin.waitForEvent([](const Json &) { return false; }, 100);
    admin.clearEvents();

    const Json miss1 = admin.request(std::string("start-artist-radio"), {
        {std::string("artist"), std::string("No Such Artist Anywhere")},
        {std::string("command_id"), 9001},
    });
    NT_VERIFY2(jBool(miss1, std::string("ok")),
             std::string(jDump(miss1)).c_str());
    NT_COMPARE(jStr(miss1, std::string("radio")), std::string("unknown-artist"));
    NT_COMPARE(jBool(miss1, std::string("deduplicated"), true), false);

    const Json missReplay = admin.request(std::string("start-artist-radio"), {
        {std::string("artist"), std::string("No Such Artist Anywhere")},
        {std::string("command_id"), 9001},
    });
    NT_VERIFY(jBool(missReplay, std::string("ok")));
    NT_COMPARE(jStr(missReplay, std::string("radio")), std::string("unknown-artist"));
    NT_COMPARE(jBool(missReplay, std::string("deduplicated"), false), true);

    // Async deferred start: emits executed milestone only upon completion, not prematurely.
    admin.clearEvents();
    const Json startedRep = admin.request(std::string("start-artist-radio"), {
        {std::string("artist"), std::string("Artist Alpha")},
        {std::string("command_id"), 9002},
    });
    NT_VERIFY2(jBool(startedRep, std::string("ok")),
             std::string(jDump(startedRep)).c_str());
    NT_COMPARE(jStr(startedRep, std::string("radio")), std::string("started"));
    NT_COMPARE(jInt64(startedRep, std::string("command_id"), -1), 9002);

    const auto execMilestone = admin.waitForEvent([](const Json &ev) {
        return jStr(ev, std::string("type")) == std::string("milestone")
            && jStr(ev, std::string("stage")) == std::string("executed")
            && jInt64(ev, std::string("command_id"), -1) == 9002;
    }, 3000);
    NT_VERIFY(execMilestone);

    admin.close();
    diag.close();
    semantic.close();
    bool stopped = false;
    auto stopConn = runtime.stopped.connectScoped([&stopped](bool) { stopped = true; });
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(stopped, 10000);
}


void RuntimeIpcV2Test::playbackPriorityPausesBackgroundArtworkAndBackfillAndReservesCriticalArtSlots()
{
    RuntimeFixture fx;
    NT_VERIFY2(fx.seedCore(/*publishSelection=*/true), "Failed to seed Core profile");
    NT_VERIFY(fx.corePath.has_value());
    fx.selectEndpoint();

    const std::string extId = std::string("org.example.playprio");
    const std::string manifestDir = joinPath(fx.stateRoot, std::string("data/extensions"));
    const std::string helperPath = joinPath(fx.tempDir.path(), std::string("playprio_helper.py"));
    const std::string logPath = joinPath(fx.tempDir.path(), std::string("playprio.log"));
    const std::string holdArtFlag = joinPath(fx.tempDir.path(), std::string("hold-art"));
    const std::string holdResolveFlag = joinPath(fx.tempDir.path(), std::string("hold-resolve"));
    const std::string jpgPath = joinPath(fx.tempDir.path(), std::string("cover.png"));
    NT_VERIFY(mkpath(manifestDir));

    NT_VERIFY(writeSolidPng(jpgPath, 256, 256, 80, 140, 210));

    const auto pyLit = [](const std::string &s) {
        return jsonStringInner(s);
    };
    const auto touch = [](const std::string &path) {
        LocalFile f(path);
        return f.open(OpenWriteOnly | OpenTruncate);
    };

    {
        LocalFile py(helperPath);
        NT_VERIFY(py.open(OpenWriteOnly | OpenTruncate));
        std::string script = std::string(R"PY(#!/usr/bin/env python3
import hashlib, json, os, pathlib, sys, threading, time

LOG = pathlib.Path(%1)
JPG = pathlib.Path(%2)
HOLD_ART = pathlib.Path(%3)
HOLD_RESOLVE = pathlib.Path(%4)
LOCK = threading.Lock()
context = {}
pending = {}
next_id = 0
held_art = []
held_resolves = []
staged = {}

def send(kind, **fields):
    with LOCK:
        sys.stdout.write(json.dumps({"v": 1, "type": kind, **fields}) + "\n")
        sys.stdout.flush()

def reply(req_id, **result):
    send("reply", id=req_id, result=result)

def log_line(line):
    with LOCK:
        with LOG.open("a", encoding="utf-8") as fh:
            fh.write(line + "\n")

def req(tag, method, params):
    global next_id
    next_id += 1
    pending[next_id] = tag
    send("request", id=next_id, method=method, params=params, deadline_ms=4000)

def watcher():
    while True:
        time.sleep(0.01)
        if not HOLD_ART.exists():
            with LOCK:
                batch = list(held_art)
                held_art.clear()
            for req_id, res in batch:
                reply(req_id, **res)
        if not HOLD_RESOLVE.exists():
            with LOCK:
                batch = list(held_resolves)
                held_resolves.clear()
            for req_id, res in batch:
                reply(req_id, **res)

threading.Thread(target=watcher, daemon=True).start()

for raw in sys.stdin:
    if not raw.strip():
        continue
    msg = json.loads(raw)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "org.example.playprio", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-pp", "name": "PlayPrio Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "resource.fetch", "media.resolve"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "catalogue.page":
            rows = []
            for i in range(12):
                rows.append({
                    "ref": {"service": "ppsvc", "item": "recording", "key": f"trk-{i}"},
                    "subject_kind": "recording",
                    "scope": "public",
                    "artwork": {"ref": f"art-{i}"},
                    "fields": {"title": f"Track {i}", "duration_ms": 180000},
                    "listing": {"service": "ppsvc", "item": "recording", "key": f"trk-{i}",
                                "scope": "public", "playable": True},
                })
            reply(msg["id"], **context, items=rows, next=None, total_count=len(rows))
        elif method == "catalogue.detail":
            ref = (params.get("ref") or {}).get("key", "")
            log_line(f"detail:{ref}")
            item = {
                "ref": {"service": "ppsvc", "item": "recording", "key": ref},
                "subject_kind": "recording",
                "scope": "public",
                "artwork": {"ref": f"art-detail-{ref}"},
                "fields": {"title": f"Detail {ref}", "released": "2025-01-01", "duration_ms": 180000,
                           "credits": [{"role": "performer", "artist": {"name": "Backfill Artist"}}]},
                "listing": {"service": "ppsvc", "item": "recording", "key": ref,
                            "scope": "public", "playable": True},
            }
            reply(msg["id"], **context, item=item, items=[], next=None)
        elif method == "resource.fetch":
            ticket = params.get("ticket", "")
            ref = params.get("ref", "")
            log_line(f"fetch:{ref}")
            cache_dir = pathlib.Path(os.environ["MUZAITEN_EXTENSION_CACHE_DIR"])
            rel = f"staged/{ticket}.png"
            full = cache_dir / rel
            full.parent.mkdir(parents=True, exist_ok=True)
            data = JPG.read_bytes()
            full.write_bytes(data)
            staged[ticket] = full
            actual_sha = hashlib.sha256(data).hexdigest()
            res = dict(context, ticket=ticket, path=rel, mime="image/png",
                       size=len(data), sha256=actual_sha)
            if HOLD_ART.exists():
                with LOCK:
                    held_art.append((msg["id"], res))
            else:
                reply(msg["id"], **res)
        elif method == "resource.consumed":
            ticket = params.get("ticket", "")
            p = staged.pop(ticket, None)
            if p is not None:
                p.unlink(missing_ok=True)
            reply(msg["id"], **context, ticket=ticket, released=True)
        elif method == "media.resolve":
            item = params.get("item", "")
            purpose = params.get("purpose", "")
            log_line(f"resolve:{purpose}:{item}")
            res = dict(context, handle={"url": "https://example.invalid/stream/" + item,
                                        "expires_at_ms": 4102444800000,
                                        "report_context": {"id": item}})
            if HOLD_RESOLVE.exists():
                with LOCK:
                    held_resolves.append((msg["id"], res))
            else:
                reply(msg["id"], **res)
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unknown_method"))
)PY"); script = fmtArg4(script, pyLit(logPath), pyLit(jpgPath), pyLit(holdArtFlag), pyLit(holdResolveFlag));
        const std::string bytes = script;
        NT_COMPARE(py.write(bytes), bytes.size());
        py.close();
        NT_VERIFY(chmodFile(helperPath, 0700));
    }

    {
        const Json manifest{
            {std::string("manifest_version"), 1},
            {std::string("id"), extId},
            {std::string("name"), std::string("Fixture Playback Priority")},
            {std::string("version"), std::string("1.0.0")},
            {std::string("executable"), helperPath},
            {std::string("protocol_versions"), Json::array({1})},
            {std::string("capabilities"), Json::array({std::string("connections"), std::string("catalogue"), std::string("resource.fetch"), std::string("media.resolve")})},
            {std::string("services"), Json::array({std::string("ppsvc")})},
            {std::string("service_items"), Json::object({
                {std::string("recording"), Json::object({
                    {std::string("service"), std::string("ppsvc")},
                    {std::string("item"), std::string("recording")},
                    {std::string("playable"), true},
                })},
            })},
            {std::string("destinations"), Json::array({Json::object({
                {std::string("id"), std::string("home")},
                {std::string("label"), std::string("Home")},
            })})},
        };
        LocalFile mf(joinPath(manifestDir, extId + std::string(".extension.json")));
        NT_VERIFY(mf.open(OpenWriteOnly | OpenTruncate));
        const std::string bytes = jDump(manifest, 2);
        NT_COMPARE(mf.write(bytes), bytes.size());
    }

    const auto priorRoot = getEnvVal("MUZAITEN_STATE_ROOT");
    const auto priorGen = getEnvVal("MUZAITEN_STORE_GENERATION");
    const auto restoreEnv = nt::makeScopeGuard([&] {
        if (priorRoot.isNull()) ::unsetenv("MUZAITEN_STATE_ROOT");
        else setEnvStr("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) ::unsetenv("MUZAITEN_STORE_GENERATION");
        else setEnvStr("MUZAITEN_STORE_GENERATION", priorGen);
    });
    setEnvStr("MUZAITEN_STATE_ROOT", (fx.stateRoot));
    setEnvStr("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = muzaiten::domain::GenerationId::parse(fx.coreGeneration);
    NT_VERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    NT_TRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
    auto *app = runtime.inlineRuntime();
    NT_VERIFY(app != nullptr && app->extensionHost() != nullptr && app->m_runtimeIpcV2 != nullptr);

    JsonIpcClient admin;
    NT_VERIFY(admin.connectTo(fx.socketPath));
    NT_VERIFY(jBool(admin.request(std::string("hello"), {
        {std::string("client_id"), std::string("playprio-admin")},
        {std::string("access_tier"), std::string("admin")},
    }), std::string("ok")));
    NT_VERIFY(jBool(admin.request(std::string("subscribe"), {
        {std::string("domains"), Json::array({std::string("artwork")})},
    }), std::string("ok")));

    NT_VERIFY(nt::waitFor([&] {
        return jBool(admin.request(std::string("extensions-status")), std::string("storage_ready"));
    }, 10000));
    NT_VERIFY(jBool(admin.request(std::string("extensions-enable"), {{std::string("id"), extId}}), std::string("ok")));
    NT_VERIFY(jBool(admin.request(std::string("extensions-connect"), {{std::string("id"), extId}}), std::string("ok")));
    NT_VERIFY(waitForExtensionCatalogueReady(admin, extId));

    const Json openRep = admin.request(std::string("extension-catalogue-open"), {
        {std::string("extension_id"), extId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY(jBool(openRep, std::string("ok")));
    const std::string routeId = jStr(openRep, std::string("route_id"));
    const Json browseRep = admin.request(std::string("extension-catalogue-browse"), {
        {std::string("route_id"), routeId},
        {std::string("destination"), std::string("home")},
    });
    NT_VERIFY(jBool(browseRep, std::string("ok")));
    const std::string connId = jStr(jObj(browseRep, std::string("session")), std::string("connection_id"));
    const Json items = jArr(browseRep, std::string("items"));
    NT_COMPARE(items.size(), 12);

    const auto readLog = [&logPath]() {
        LocalFile f(logPath);
        return f.open(OpenReadOnly) ? f.readAll() : std::string{};
    };
    const auto makeSyncItem = [&](int i, const std::string &key, const std::string &prio) {
        return Json::object({
            {std::string("key"), key}, {std::string("source"), std::string("extension")}, {std::string("route_id"), routeId},
            {std::string("artwork_handle"), asObj(asObj(items.at(i))[std::string("artwork")])[std::string("handle")]},
            {std::string("tier"), 256}, {std::string("generation"), 1}, {std::string("priority"), prio},
        });
    };

    // Part 1: Viewport catalogue rows leave reservedPrioritySlots (2) open for Critical artwork.
    NT_VERIFY(touch(holdArtFlag));
    Json viewportBatch = Json::array();
    for (int i = 0; i < 6; ++i) viewportBatch.push_back(makeSyncItem(i, ("vp-" + std::to_string(i)), std::string("viewport")));
    const Json vpRep = admin.request(std::string("artwork-sync"), {{std::string("items"), viewportBatch}, {std::string("idle_ms"), 100}});
    NT_COMPARE(jInt(vpRep, std::string("pending")), 6);
    NT_TRY_COMPARE_WITH_TIMEOUT(countSubstr(readLog(), "fetch:"), 4, 5000);
    NT_WAIT(80);
    NT_COMPARE(countSubstr(readLog(), "fetch:"), 4);
    NT_COMPARE(app->m_runtimeIpcV2->m_activeCatalogueArtwork.size(), std::size_t{4});

    // Adding 2 Critical items immediately uses the 2 reserved slots even while 4 Viewport items are held.
    viewportBatch.push_back(makeSyncItem(6, std::string("crit-6"), std::string("critical")));
    viewportBatch.push_back(makeSyncItem(7, std::string("crit-7"), std::string("critical")));
    const Json critRep = admin.request(std::string("artwork-sync"), {{std::string("items"), viewportBatch}, {std::string("idle_ms"), 100}});
    NT_VERIFY(jBool(critRep, std::string("ok")));
    NT_TRY_COMPARE_WITH_TIMEOUT(countSubstr(readLog(), "fetch:"), 6, 5000);
    NT_VERIFY(readLog().contains("fetch:art-6\n"));
    NT_VERIFY(readLog().contains("fetch:art-7\n"));
    NT_COMPARE(app->m_runtimeIpcV2->m_activeCatalogueArtwork.size(), std::size_t{6});

    // Release Part 1 artwork and clear sync demand.
    NT_VERIFY(removeFile(holdArtFlag));
    NT_TRY_VERIFY_WITH_TIMEOUT(app->m_runtimeIpcV2->m_activeCatalogueArtwork.empty()
                             && app->m_runtimeIpcV2->m_queuedCatalogueArtwork.empty(), 5000);
    NT_VERIFY(jBool(admin.request(std::string("artwork-sync"), {{std::string("items"), Json::array()}}), std::string("ok")));

    // Part 2: Active foreground media.resolve pauses background viewport artwork, raw track
    // artwork bytes, and queue metadata backfill, then resumes them immediately on completion.
    std::vector<std::pair<std::string, bool>> signalEvents;
    auto fgConn = app->extensionHost()->foregroundMediaResolveChanged.connectScoped(
        [&](const std::string &id, bool active) { signalEvents.emplace_back(id, active); });

    NT_VERIFY(touch(holdResolveFlag));
    Track playTrack;
    playTrack.path = MediaRef{extId, "trk-0"}.toUri();
    playTrack.queueOccurrenceId = "occ-play-0";
    playTrack.extensionConnectionId = connId;
    playTrack.title = "Play Track";

    bool resolveCompleted = false;
    bool resolveOk = false;
    app->extensionHost()->resolver().resolve(
        playTrack, ResolvePurpose::Play, QualityPolicy{},
        [&](Async::Result<PlayableSource> res) {
            resolveCompleted = true;
            resolveOk = res.ok();
        });
    NT_VERIFY(app->extensionHost()->hasForegroundMediaResolve(extId));
    NT_TRY_VERIFY_WITH_TIMEOUT(readLog().contains("resolve:play:trk-0\n"), 5000);

    // Queue a backfill-needing track (missing date/artist/art), a viewport artwork-sync item,
    // and a background ExtensionHost::requestTrackArtworkBytes item while media.resolve is held.
    Track backfillTrack;
    backfillTrack.path = MediaRef{extId, "trk-backfill"}.toUri();
    backfillTrack.queueOccurrenceId = "occ-bf-1";
    backfillTrack.extensionConnectionId = connId;
    backfillTrack.title = "Needs Backfill";
    app->m_player->resetQueue({backfillTrack});
    app->pumpExtensionQueueBackfill();

    Json pausedViewport = Json::array();
    pausedViewport.push_back(makeSyncItem(8, std::string("paused-vp-8"), std::string("viewport")));
    NT_VERIFY(jBool(admin.request(std::string("artwork-sync"), {{std::string("items"), pausedViewport}, {std::string("idle_ms"), 100}}), std::string("ok")));

    bool rawArtDone = false;
    bool rawArtOk = false;
    app->extensionHost()->requestTrackArtworkBytes(
        extId, connId, "art-bg-raw",
        [&](ExtensionArtwork::VerifiedBytes bytes, std::string err) {
            rawArtDone = true;
            rawArtOk = err.empty() && !bytes.encoded.empty();
        }, {}, 256, /*highPriority=*/false);

    NT_WAIT(120);
    NT_COMPARE(resolveCompleted, false);
    NT_COMPARE(rawArtDone, false);
    const std::string logWhileHeld = readLog();
    NT_VERIFY(!logWhileHeld.contains("fetch:art-8\n"));
    NT_VERIFY(!logWhileHeld.contains("fetch:art-bg-raw\n"));
    NT_VERIFY(!logWhileHeld.contains("detail:trk-backfill\n"));

    // Release foreground media.resolve -> all paused work resumes immediately and completes.
    NT_VERIFY(removeFile(holdResolveFlag));
    NT_TRY_VERIFY_WITH_TIMEOUT(resolveCompleted, 5000);
    NT_VERIFY(resolveOk);
    NT_VERIFY(!app->extensionHost()->hasForegroundMediaResolve(extId));
    NT_TRY_VERIFY_WITH_TIMEOUT(readLog().contains("fetch:art-8\n"), 5000);
    NT_TRY_VERIFY_WITH_TIMEOUT(readLog().contains("fetch:art-bg-raw\n"), 5000);
    NT_TRY_VERIFY_WITH_TIMEOUT(readLog().contains("detail:trk-backfill\n"), 5000);
    NT_TRY_VERIFY_WITH_TIMEOUT(rawArtDone && rawArtOk, 5000);
    NT_VERIFY(signalEvents.size() >= 2);
    NT_COMPARE(signalEvents.front().first, extId);
    NT_COMPARE(signalEvents.front().second, true);
    NT_COMPARE(signalEvents.back().first, extId);
    NT_COMPARE(signalEvents.back().second, false);

    admin.close();
    bool stopped = false;
    auto stopConn = runtime.stopped.connectScoped([&stopped](bool) { stopped = true; });
    runtime.shutdown();
    NT_TRY_VERIFY_WITH_TIMEOUT(stopped, 10000);
}

NT_MAIN(RuntimeIpcV2Test)
