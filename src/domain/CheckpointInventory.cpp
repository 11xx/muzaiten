#include "domain/CheckpointInventory.h"
#include "domain/CheckpointGenreSettings.h"

#include "domain/CorePlaylists.h"
#include "domain/PairProtocol.h"

#include "musicdata/ReaderRules.h"
#include "musicdata/RecordMerge.h"
#include "musicdata/RecordReferences.h"
#include "musicdata/TypeId.h"
#include "native/Crypto.h"
#include "native/Json.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <map>
#include <set>
#include <sys/stat.h>
#include <unistd.h>

namespace muzaiten::domain::detail {
namespace {

using namespace musicdata;
using enum RecordKind;
using Clock = std::chrono::steady_clock;
using Check = std::function<void()>;

// A restore refuses a record above CatalogueBatch::maxRecordBytes, so the hints
// of a long queue are written as several records. One hint is at most 64 KiB.
constexpr std::size_t maxQueueHintPartBytes = CatalogueBatch::maxRecordBytes / 2;

constexpr RowId rank(RecordKind kind) { return static_cast<RowId>(kind); }
Value number(std::uint64_t n) { return {n}; }
Value signedNumber(RowId n) { return n < 0 ? Value{Negative{std::uint64_t(-(n + 1))}} : number(n); }

std::string hex(const Digest &digest)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(digest.size() * 2);
    for (const std::uint8_t b : digest) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0Fu]);
    }
    return out;
}

std::string_view inventoryKey(RecordKind kind)
{
    switch (kind) {
    case History: return "histories";
    case Collection: return "collections";
    case Section: return "playlists";
    default: return {};
    }
}

const std::array<std::string_view, 4> inventoryKeys{"listeners", "histories", "playlists", "collections"};

struct ScanProgress {
    const Database &db;
    const Check &check;
    std::exception_ptr failure;

    ScanProgress(const Database &owner, const Check &checkpoint) : db(owner), check(checkpoint)
    {
        sqlite3_progress_handler(db.get(), 4096, [](void *raw) {
            auto &self = *static_cast<ScanProgress *>(raw);
            try {
                self.check();
                return 0;
            } catch (...) {
                self.failure = std::current_exception();
                return 1;
            }
        }, this);
    }
    ~ScanProgress() { sqlite3_progress_handler(db.get(), 0, nullptr, nullptr); }
};

void cancel(const std::function<bool()> &cancelled)
{
    if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Checkpoint cancelled");
}

bool delivery(const Value &body)
{
    return textMember(body, "kind") == "org.muzaiten.delivery-obligation/1";
}

bool containsBytes(ByteView haystack, std::string_view needle)
{
    const std::string_view view(reinterpret_cast<const char *>(haystack.data()), haystack.size());
    return view.find(needle) != std::string_view::npos;
}

bool hasSectionSubjectHint(ByteView body)
{
    return containsBytes(body, "occurrence_") || containsBytes(body, "version_")
        || containsBytes(body, "revision_") || containsBytes(body, "proposal_")
        || containsBytes(body, "episode_");
}

const Bytes &namedPrefix(RecordKind kind)
{
    static const auto table = [] {
        std::array<Bytes, static_cast<std::size_t>(RecordKind::Count)> prefixes;
        for (std::size_t i = 0; i < prefixes.size(); ++i) {
            const auto rk = static_cast<RecordKind>(i);
            auto bytes = encodeRecord(stringValue(recordName(rk)));
            bytes.insert(bytes.begin(), 0xa1);
            prefixes[i] = std::move(bytes);
        }
        return prefixes;
    }();
    return table[static_cast<std::size_t>(kind)];
}

struct QueryResetGuard {
    Query &query;
    ~QueryResetGuard()
    {
        try {
            query.reset();
        } catch (...) {
        }
    }
};

Value occurrenceFallback(std::string_view listen, std::string_view occurrence)
{
    auto extension = object();
    setMember(extension, "kind", stringValue("org.muzaiten.recovery-listen-occurrence/1"));
    setMember(extension, "class", stringValue("personal"));
    Value::Array about;
    about.push_back(stringValue(listen));
    setMember(extension, "about", Value{std::move(about)});
    setMember(extension, "value", stringValue(occurrence));
    return extension;
}

RowId integerField(const Value &map, std::string_view key)
{
    const auto *entry = member(map, key);
    if (const auto *n = get<std::uint64_t>(entry); n && *n <= static_cast<std::uint64_t>(INT64_MAX))
        return static_cast<RowId>(*n);
    if (const auto *n = get<Negative>(entry); n && n->argument <= static_cast<std::uint64_t>(INT64_MAX))
        return -1 - static_cast<RowId>(n->argument);
    fail(CoreErrorCode::RecoveryRequired, "Invalid checkpoint recovery integer");
}

Bytes encodeArchiveManifest(std::string_view playlist, bool retired, std::uint64_t count,
    std::string_view snapshot, std::string_view generation)
{
    auto payload = object();
    setMember(payload, "retired", Value{retired});
    setMember(payload, "count", number(count));
    setMember(payload, "snapshot", stringValue(snapshot));
    setMember(payload, "generation", stringValue(generation));
    auto ext = object();
    setMember(ext, "kind", stringValue(checkpointArchiveManifestKind));
    setMember(ext, "class", stringValue("private"));
    Value::Array about;
    about.push_back(stringValue(playlist));
    setMember(ext, "about", Value{std::move(about)});
    setMember(ext, "value", std::move(payload));
    return encodeNamed(Ext, ext);
}

Bytes encodeArchiveRow(std::string_view playlist, std::string_view snapshot,
    RecordKind kind, RowId seq, ByteView rawBody)
{
    auto payload = object();
    setMember(payload, "snapshot", stringValue(snapshot));
    setMember(payload, "record", stringValue(recordName(kind)));
    setMember(payload, "sequence", signedNumber(seq));
    setMember(payload, "body", Value{Bytes(rawBody.begin(), rawBody.end())});
    auto ext = object();
    setMember(ext, "kind", stringValue(checkpointArchiveRowKind));
    setMember(ext, "class", stringValue("private"));
    Value::Array about;
    about.push_back(stringValue(playlist));
    setMember(ext, "about", Value{std::move(about)});
    setMember(ext, "value", std::move(payload));
    return encodeNamed(Ext, ext);
}

void addQueueMetadata(Value &section, Query &row)
{
    if (row.null(4)) return;
    auto queue = object();
    for (const auto &[column, name] : {std::pair{4, "role"}, {5, "key"}, {6, "name"}, {9, "source_kind"},
        {10, "source_playlist"}, {11, "source_name"}, {14, "radio_session"}}) {
        if (!row.null(column)) setMember(queue, name, stringValue(row.text(column)));
    }
    for (const auto &[column, name] : {std::pair{7, "current_index"}, {8, "play_next_index"},
        {12, "saved_at"}, {13, "ring_sequence"}})
        setMember(queue, name, signedNumber(row.integer(column)));
    if (!get<Value::Map>(member(section, "extensions"))) setMember(section, "extensions", object());
    setMember(*editMember(section, "extensions"), "org.muzaiten.recovery-queue.v1", std::move(queue));
}

std::string historicalSectionDigest(std::string_view segmentDigestHex, std::string_view playlist,
    const std::vector<HistoricalSectionRow> &rows)
{
    Sha256 hash;
    constexpr std::string_view tag = checkpointHistoricalSectionKind;
    hash.add({reinterpret_cast<const std::uint8_t *>(tag.data()), tag.size()});
    hash.add(encodeRecord(stringValue(segmentDigestHex)));
    hash.add(encodeRecord(stringValue(playlist)));
    for (const auto &row : rows) {
        Value::Array entry;
        entry.push_back(stringValue(recordName(row.kind)));
        entry.push_back(signedNumber(row.seq));
        entry.push_back(Value{row.body});
        hash.add(encodeRecord(Value{std::move(entry)}));
    }
    return hex(hash.finish());
}

int archiveRowGroup(RecordKind kind)
{
    if (kind == Occurrence) return 0;
    if (kind == Former) return 1;
    return 2;
}

void collectSectionRowIds(RecordKind kind, const Value &body, std::set<std::string> &out)
{
    if (kind == Occurrence || kind == Former || kind == Version || kind == Revision || kind == Proposal) {
        if (const auto recId = textMember(body, "id"); !recId.empty())
            out.emplace(recId);
    } else if (kind == Trace) {
        for (const auto &episode : items(member(body, "episodes"))) {
            if (const auto epId = textMember(episode, "id"); !epId.empty())
                out.emplace(epId);
        }
    }
}

void checkCheckpointIdentity(std::string_view id, std::string_view expected, CoreErrorCode errorCode)
{
    try {
        const auto parsed = TypeId::parse(id);
        if (parsed.prefix != expected)
            fail(errorCode, "ID-KIND");
        if (parsed.format() != id)
            fail(errorCode, "ID-TYPEID");
    } catch (const CodecError &) {
        fail(errorCode, "ID-TYPEID");
    }
}

RowId integerField(const Value &map, std::string_view key, CoreErrorCode errorCode)
{
    const auto *entry = member(map, key);
    if (const auto *n = get<std::uint64_t>(entry); n && *n <= static_cast<std::uint64_t>(INT64_MAX))
        return static_cast<RowId>(*n);
    if (const auto *n = get<Negative>(entry); n && n->argument <= static_cast<std::uint64_t>(INT64_MAX))
        return -1 - static_cast<RowId>(n->argument);
    fail(errorCode, "Invalid checkpoint recovery integer");
}

constexpr RowId withheldBody = 0;

// Identifies a body, so that the bodies of a fact on both sides can be compared
// without reading either of them again.
Bytes factDigest(ByteView raw)
{
    const auto digest = native::sha256Bytes(raw);
    return {digest.begin(), digest.begin() + 16};
}

// Older versions kept the name of a scratch file while it was in use, so a
// process that was killed left the file behind.
void removeAbandonedScratch(const std::filesystem::path &directory)
{
    namespace fs = std::filesystem;
    // A file this young may still be between its creation and its first use.
    const auto now = std::time(nullptr);
    std::error_code ec;
    for (auto entry = fs::directory_iterator(directory, ec); !ec && entry != fs::directory_iterator();
        entry.increment(ec)) {
        struct stat st{};
        if (entry->path().filename().native().starts_with("scratch-")
            && ::lstat(entry->path().c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_mtim.tv_sec < now - 60)
            ::unlink(entry->path().c_str());
    }
}

// The file has no name while it is in use, so its space is returned however
// the process ends.
Database openCheckpointScratch()
{
    namespace fs = std::filesystem;
    fs::path cacheBase;
    if (const char *xdg = std::getenv("XDG_CACHE_HOME"); xdg && xdg[0] == '/') {
        cacheBase = fs::path(xdg);
    } else if (const char *home = std::getenv("HOME"); home && home[0] == '/') {
        cacheBase = fs::path(home) / ".cache";
    }
    if (!cacheBase.empty()) {
        std::error_code ec;
        const fs::path scratchDir = cacheBase / "muzaiten" / "checkpoint-scratch";
        fs::create_directories(scratchDir, ec);
        if (!ec) {
            (void)::chmod((cacheBase / "muzaiten").c_str(), 0700);
            (void)::chmod(scratchDir.c_str(), 0700);
            struct stat st{};
            if (::lstat(scratchDir.c_str(), &st) == 0 && S_ISDIR(st.st_mode)
                && st.st_uid == ::geteuid() && !(st.st_mode & 077)) {
                removeAbandonedScratch(scratchDir);
                std::string tmpl = (scratchDir / "scratch-XXXXXX").string();
                const int fd = ::mkostemp(tmpl.data(), O_CLOEXEC);
                if (fd >= 0) {
                    (void)::fchmod(fd, 0600);
                    ::close(fd);
                    try {
                        Database opened(tmpl, true, false, CacheProfile::TransientReader);
                        ::unlink(tmpl.c_str());
                        return opened;
                    } catch (...) {
                        ::unlink(tmpl.c_str());
                    }
                }
            }
        }
    }
    return Database();
}

} // namespace

bool validLowerHexDigest(std::string_view text)
{
    if (text.size() != 64) return false;
    for (const char ch : text) {
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) return false;
    }
    return true;
}

Carrier strictCarrierValue(RowId raw, bool allowMhm, CoreErrorCode errorCode)
{
    static_assert(static_cast<RowId>(Carrier::Mzt) == 0);
    static_assert(static_cast<RowId>(Carrier::Mhm) == 1);
    static_assert(static_cast<RowId>(Carrier::Mlb) == 2);
    if (raw == static_cast<RowId>(Carrier::Mzt)) return Carrier::Mzt;
    if (raw == static_cast<RowId>(Carrier::Mhm)) {
        if (!allowMhm) fail(errorCode, "History carrier is not allowed for this portable record");
        return Carrier::Mhm;
    }
    if (raw == static_cast<RowId>(Carrier::Mlb)) return Carrier::Mlb;
    fail(errorCode, "Invalid portable carrier in store metadata");
}

std::string_view strictCarrierName(Carrier format, bool allowMhm, CoreErrorCode errorCode)
{
    switch (format) {
    case Carrier::Mzt: return "mzt";
    case Carrier::Mhm:
        if (!allowMhm) fail(errorCode, "History carrier is not allowed for this portable record");
        return "mhm";
    case Carrier::Mlb: return "mlb";
    }
    fail(errorCode, "Invalid portable carrier in store metadata");
}

Carrier validateInertExtensionRecord(const InertExtensionRecord &record, std::string_view expectedId,
    Value &decodedBody, CoreErrorCode errorCode)
{
    if (!record.digestIsBlob || record.digestBytes != 32 || !validLowerHexDigest(record.digestHex))
        fail(errorCode, "Invalid inert portable extension digest");
    if (record.seq < 0)
        fail(errorCode, "Invalid inert portable extension sequence");
    const auto format = strictCarrierValue(record.rawCarrier, true, errorCode);
    try {
        decodedBody = decodeRecord(record.body);
        checkRecordShape(Ext, decodedBody, format, ValueProfile::Muzaiten);
        checkSemanticRecord(Ext, decodedBody);
    } catch (const CodecError &error) {
        fail(errorCode, std::string("Invalid inert portable extension: ") + error.what());
    }
    if (!isPortableConfigurationExt(decodedBody) || textMember(decodedBody, "id") != expectedId)
        fail(errorCode, "Invalid inert portable extension dependency");
    return format;
}

void validateRecoveryPassageFields(Carrier format, RowId sequence, const Value &scope,
    const Value &body, CoreErrorCode errorCode)
{
    const auto *scopeMap = get<Value::Map>(&scope);
    if (!scopeMap)
        fail(errorCode, "Invalid recovery passage scope");
    bool seenPlaylist = false, seenGeneration = false, seenSelection = false;
    for (const auto &[rawKey, val] : *scopeMap) {
        if (!std::holds_alternative<std::string>(rawKey.data))
            fail(errorCode, "Invalid recovery passage scope");
        const auto key = asText(rawKey);
        if (key == "playlist") {
            seenPlaylist = true;
            if (format != Carrier::Mzt)
                fail(errorCode, "Invalid catalogue source coordinates");
            const auto *text = get<std::string>(&val);
            if (!text) fail(errorCode, "Invalid catalogue source coordinates");
            checkCheckpointIdentity(*text, "playlist", errorCode);
        } else if (key == "generation") {
            seenGeneration = true;
            if (format == Carrier::Mzt)
                fail(errorCode, "Invalid catalogue source coordinates");
            const auto *text = get<std::string>(&val);
            if (!text) fail(errorCode, "Invalid catalogue source coordinates");
            checkCheckpointIdentity(*text, "generation", errorCode);
        } else if (key == "origin") {
            if (std::holds_alternative<std::monostate>(val.data)) {
                // Null origin is allowed for redacted document headers.
            } else if (const auto *tag = get<Tag>(&val)) {
                if (!isWithheld(val) || !tag->item
                    || !std::holds_alternative<std::string>(tag->item->data)
                    || !oneOf(asText(*tag->item), "public|personal|private|unclassified"))
                    fail(errorCode, "Invalid catalogue source coordinates");
            } else if (const auto *text = get<std::string>(&val)) {
                checkCheckpointIdentity(*text, "origin", errorCode);
            } else {
                fail(errorCode, "Invalid catalogue source coordinates");
            }
        } else if (key == "selection") {
            seenSelection = true;
            if (format != Carrier::Mhm)
                fail(errorCode, "Invalid recovery passage scope");
            const auto *selMap = get<Value::Map>(&val);
            if (!selMap || selMap->size() != 2)
                fail(errorCode, "Invalid recovery passage scope");
            bool seenListeners = false, seenHistories = false;
            for (const auto &[selKeyRaw, selVal] : *selMap) {
                if (!std::holds_alternative<std::string>(selKeyRaw.data))
                    fail(errorCode, "Invalid recovery passage scope");
                const auto selKey = asText(selKeyRaw);
                std::string_view expectedKind;
                if (selKey == "listeners") {
                    seenListeners = true;
                    expectedKind = "listener";
                } else if (selKey == "histories") {
                    seenHistories = true;
                    expectedKind = "history";
                } else {
                    fail(errorCode, "Invalid recovery passage scope");
                }
                const auto *arr = get<Value::Array>(&selVal);
                if (!arr)
                    fail(errorCode, "Invalid recovery passage scope");
                std::string_view previous;
                for (const auto &item : *arr) {
                    const auto *id = get<std::string>(&item);
                    if (!id)
                        fail(errorCode, "Invalid recovery passage scope");
                    checkCheckpointIdentity(*id, expectedKind, errorCode);
                    if (*id <= previous)
                        fail(errorCode, "Invalid recovery passage scope");
                    previous = *id;
                }
            }
            if (!seenListeners || !seenHistories)
                fail(errorCode, "Invalid recovery passage scope");
        } else {
            fail(errorCode, "Invalid recovery passage scope");
        }
    }
    // An empty scope map represents an unknown legacy migrated source header.
    // Any populated scope must retain the carrier's required header fields.
    if (!scopeMap->empty()) {
        if (format == Carrier::Mzt && !seenPlaylist)
            fail(errorCode, "Invalid recovery passage scope");
        if (format == Carrier::Mlb && !seenGeneration)
            fail(errorCode, "Invalid recovery passage scope");
        if (format == Carrier::Mhm && (!seenGeneration || !seenSelection))
            fail(errorCode, "Invalid recovery passage scope");
    }
    if (!get<Value::Map>(&body))
        fail(errorCode, "Invalid scoped recovery passage");
    const auto kind = textMember(body, "kind");
    if (sequence < 1 || items(member(body, "about")).empty() || kind.starts_with("org.muzaiten.recovery-")
        || kind == "org.muzaiten.delivery-obligation/1")
        fail(errorCode, "Invalid scoped recovery passage");
    try {
        checkRecordShape(Ext, body, format, ValueProfile::Muzaiten);
        checkSemanticRecord(Ext, body);
    } catch (const CodecError &error) {
        fail(errorCode, std::string("Invalid scoped recovery passage: ") + error.what());
    }
}

ParsedArchiveManifest validateArchiveManifest(const Value &ext, CoreErrorCode errorCode)
{
    const auto &about = items(member(ext, "about"));
    if (about.size() != 1 || !std::holds_alternative<std::string>(about[0].data))
        fail(errorCode, "Recovery extension needs one subject");
    const auto playlist = std::string(asText(about[0]));
    checkCheckpointIdentity(playlist, "playlist", errorCode);
    if (textMember(ext, "class") != "private")
        fail(errorCode, "Invalid archived section manifest class");
    const auto *payload = member(ext, "value");
    const auto *payloadMap = get<Value::Map>(payload);
    if (!payloadMap)
        fail(errorCode, "Invalid archived section manifest in checkpoint");
    for (const auto &[rawKey, _] : *payloadMap) {
        if (!std::holds_alternative<std::string>(rawKey.data)
            || !oneOf(asText(rawKey), "retired|count|snapshot|generation"))
            fail(errorCode, "Invalid archived section manifest in checkpoint");
    }
    const auto *retiredFlag = get<bool>(member(*payload, "retired"));
    if (!retiredFlag)
        fail(errorCode, "Invalid archived section manifest state");
    const auto count = integerField(*payload, "count", errorCode);
    if (count < 0)
        fail(errorCode, "Invalid archived section manifest count");
    const auto *snapshotVal = get<std::string>(member(*payload, "snapshot"));
    if (!snapshotVal || !validLowerHexDigest(*snapshotVal))
        fail(errorCode, "Invalid archived section manifest snapshot digest");
    const auto *genVal = get<std::string>(member(*payload, "generation"));
    if (!genVal)
        fail(errorCode, "Invalid archived section manifest generation");
    checkCheckpointIdentity(*genVal, "generation", errorCode);
    return {playlist, *retiredFlag, static_cast<std::uint64_t>(count), *snapshotVal, *genVal};
}

void validateArchiveRowFields(const Value &ext, std::string &playlist,
    std::optional<std::string> &snapshot, RecordKind &recKind, RowId &seq,
    Bytes &rowBody, CoreErrorCode errorCode)
{
    const auto &about = items(member(ext, "about"));
    if (about.size() != 1 || !std::holds_alternative<std::string>(about[0].data))
        fail(errorCode, "Recovery extension needs one subject");
    playlist = std::string(asText(about[0]));
    checkCheckpointIdentity(playlist, "playlist", errorCode);
    const auto *payload = member(ext, "value");
    const auto *payloadMap = get<Value::Map>(payload);
    if (!payloadMap)
        fail(errorCode, "Invalid archived section row in checkpoint");
    for (const auto &[rawKey, _] : *payloadMap) {
        if (!std::holds_alternative<std::string>(rawKey.data)
            || !oneOf(asText(rawKey), "snapshot|record|sequence|body"))
            fail(errorCode, "Invalid archived section row in checkpoint");
    }
    const auto *recName = get<std::string>(member(*payload, "record"));
    if (!recName)
        fail(errorCode, "Invalid archived section row in checkpoint");
    try {
        recKind = recordKind(*recName);
    } catch (const CodecError &) {
        fail(errorCode, "Unknown archived section row kind");
    }
    if (recKind != Occurrence && recKind != Former && (recKind < Version || recKind > Binding))
        fail(errorCode, "Unknown archived section row kind");
    const auto *raw = get<Bytes>(member(*payload, "body"));
    if (!raw)
        fail(errorCode, "Invalid archived section row");
    seq = integerField(*payload, "sequence", errorCode);
    snapshot.reset();
    if (const auto *snapMember = member(*payload, "snapshot")) {
        const auto *snapText = get<std::string>(snapMember);
        if (!snapText || !validLowerHexDigest(*snapText))
            fail(errorCode, "Invalid archived section row snapshot digest");
        snapshot = *snapText;
    }
    rowBody = *raw;
}

std::pair<std::string, std::string> validateListenOccurrenceWitness(const Value &ext, CoreErrorCode errorCode)
{
    const auto &about = items(member(ext, "about"));
    if (about.size() != 1 || !std::holds_alternative<std::string>(about[0].data))
        fail(errorCode, "Recovery extension needs one subject");
    const auto listen = std::string(asText(about[0]));
    checkCheckpointIdentity(listen, "listen", errorCode);
    const auto *cls = get<std::string>(member(ext, "class"));
    if (!cls || !oneOf(*cls, "personal|private"))
        fail(errorCode, "Invalid recovery occurrence witness class");
    const auto *placeVal = get<std::string>(member(ext, "value"));
    if (!placeVal)
        fail(errorCode, "Invalid checkpoint recovery text");
    const auto place = *placeVal;
    checkCheckpointIdentity(place, "occurrence", errorCode);
    return {listen, place};
}

void sortArchiveSnapshotRows(std::vector<ArchiveSnapshotRow> &rows)
{
    std::ranges::sort(rows, [](const ArchiveSnapshotRow &a, const ArchiveSnapshotRow &b) {
        const int ga = archiveRowGroup(a.kind);
        const int gb = archiveRowGroup(b.kind);
        if (ga != gb) return ga < gb;
        if (ga == 1) {
            const auto valA = decodeRecord(a.body);
            const auto valB = decodeRecord(b.body);
            const auto idA = textMember(valA, "id");
            const auto idB = textMember(valB, "id");
            if (idA != idB) return idA < idB;
            return a.body < b.body;
        }
        if (a.seq != b.seq) return a.seq < b.seq;
        if (a.kind != b.kind) return a.kind < b.kind;
        return a.body < b.body;
    });
}

std::string archiveSnapshotDigest(const std::vector<ArchiveSnapshotRow> &rows)
{
    Sha256 hash;
    constexpr std::string_view tag = checkpointArchiveManifestKind;
    hash.add({reinterpret_cast<const std::uint8_t *>(tag.data()), tag.size()});
    for (const auto &row : rows) {
        Value::Array entry;
        entry.push_back(stringValue(recordName(row.kind)));
        entry.push_back(signedNumber(row.seq));
        entry.push_back(Value{row.body});
        const auto encoded = encodeRecord(Value{std::move(entry)});
        hash.add(encoded);
    }
    return hex(hash.finish());
}

std::map<std::string, std::vector<InertExtensionRecord>> loadInertExtensionsById(const Database &core,
    const std::function<void()> &check)
{
    std::map<std::string, std::vector<InertExtensionRecord>> result;
    if (!Query(core, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='ops_portable_inert'").next())
        return result;
    Query rows(core, R"(SELECT e.digest,lower(hex(e.digest)),e.seq,e.carrier,e.body
        FROM ops_portable_inert e
        WHERE e.kind='ext'
        ORDER BY e.digest,e.seq)");
    while (rows.next()) {
        check();
        const auto raw = rows.bytes(4);
        Value body;
        try {
            body = decodeRecord(raw);
        } catch (const CodecError &) {
            continue;
        }
        const auto extId = std::string(textMember(body, "id"));
        if (extId.empty()) continue;
        const bool isBlob = rows.type(0) == SQLITE_BLOB;
        const auto digBytes = isBlob ? rows.bytes(0).size() : 0;
        const auto rawCarrier = rows.type(3) == SQLITE_INTEGER ? rows.integer(3) : RowId(-1);
        const auto seq = rows.type(2) == SQLITE_INTEGER ? rows.integer(2) : RowId(-1);
        result[extId].push_back(InertExtensionRecord{
            std::string(rows.text(1)),
            digBytes,
            isBlob,
            seq,
            rawCarrier,
            {raw.begin(), raw.end()},
        });
    }
    return result;
}

std::vector<ProtectedHistoricalSection> collectProtectedHistoricalSections(const Database &core,
    std::set<std::string> uncovered, const std::function<void()> &check)
{
    std::vector<ProtectedHistoricalSection> selected;
    if (uncovered.empty()
        || !Query(core, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='ops_portable_inert'").next())
        return selected;

    struct HeldPlaylistInfo {
        RowId rid = 0;
        std::string kind;
        bool retired = false;
        std::string revision;
        bool hasRows = false;
    };
    std::map<std::string, HeldPlaylistInfo> heldPlaylists;
    {
        Query held(core, R"(SELECT p.playlist_rid,i.public_id,p.kind,p.retired,p.current_revision,
            (EXISTS(SELECT 1 FROM occurrence o WHERE o.playlist_rid=p.playlist_rid)
             OR EXISTS(SELECT 1 FROM playlist_history h WHERE h.playlist_rid=p.playlist_rid))
            FROM playlist p JOIN identity i ON i.rid=p.playlist_rid)");
        while (held.next()) {
            check();
            heldPlaylists.emplace(std::string(held.text(1)), HeldPlaylistInfo{
                held.integer(0),
                std::string(held.text(2)),
                held.integer(3) != 0,
                std::string(held.text(4)),
                held.integer(5) != 0,
            });
        }
    }
    const bool hasProposalSegment =
        Query(core, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='ops_portable_proposal_segment'").next();

    struct CandidateHistoricalSection {
        ProtectedHistoricalSection section;
        std::string coordError;
        RowId rawCarrier = -1;
    };
    std::vector<CandidateHistoricalSection> sections;
    {
        Query rows(core, R"(SELECT e.digest,lower(hex(e.digest)),e.seq,e.carrier,e.kind,e.body
            FROM ops_portable_inert e
            LEFT JOIN ops_portable_import imp ON imp.digest=e.digest
            WHERE e.kind IN ('header','section','occurrence','former','version','revision','trace','baseline','proposal','binding')
            ORDER BY coalesce(imp.core_frontier,0) DESC,e.digest,e.seq)");
        Bytes currentDigest;
        bool activeCapture = false;
        while (rows.next()) {
            check();
            const bool digIsBlob = rows.type(0) == SQLITE_BLOB;
            const auto digView = rows.bytes(0);
            const Bytes dig(digView.begin(), digView.end());
            const auto digHex = std::string(rows.text(1));
            const bool seqValid = rows.type(2) == SQLITE_INTEGER && rows.integer(2) >= 0;
            const auto seq = rows.integer(2);
            const bool carrierInt = rows.type(3) == SQLITE_INTEGER;
            const auto rawCarrier = carrierInt ? rows.integer(3) : RowId(-1);
            const auto kindName = std::string(rows.text(4));
            const auto recKind = recordKind(kindName);
            const auto raw = rows.bytes(5);
            if (dig != currentDigest) {
                currentDigest = dig;
                activeCapture = false;
            }
            if (recKind == Header || recKind == Section) {
                activeCapture = false;
                const bool validMzt = recKind == Header && rawCarrier == static_cast<RowId>(Carrier::Mzt);
                const bool validMlb = recKind == Section && rawCarrier == static_cast<RowId>(Carrier::Mlb);
                if (!validMzt && !validMlb
                    && rawCarrier == static_cast<RowId>(Carrier::Mhm))
                    continue;
                Value hdr;
                try {
                    hdr = decodeRecord(raw);
                } catch (const CodecError &) {
                    continue;
                }
                const auto *retFlag = get<bool>(member(hdr, "retired"));
                const auto playlistId = std::string(textMember(hdr, "playlist"));
                if (playlistId.empty() || (retFlag && *retFlag)) continue;
                const auto hpIt = heldPlaylists.find(playlistId);
                if (hpIt == heldPlaylists.end()) continue;
                const auto &hp = hpIt->second;
                if (textMember(hdr, "kind") != hp.kind) continue;
                // Do not mask an unrepaired rowless retired holding at the same revision.
                if (hp.retired && !hp.hasRows && hp.revision == textMember(hdr, "revision")) continue;
                if (hasProposalSegment && Query(core, R"(SELECT 1 FROM ops_portable_proposal_segment
                        WHERE playlist_rid=?1 AND segment=?2 LIMIT 1)", hp.rid, ByteView(dig)).next())
                    continue;
                CandidateHistoricalSection cand;
                cand.section.digestHex = digHex;
                cand.section.carrier = validMzt ? Carrier::Mzt : Carrier::Mlb;
                cand.section.playlistId = playlistId;
                cand.rawCarrier = rawCarrier;
                if (!digIsBlob || digView.size() != 32 || !validLowerHexDigest(digHex))
                    cand.coordError = "Invalid historical section digest";
                else if (!seqValid)
                    cand.coordError = "Invalid historical section sequence";
                else if (!validMzt && !validMlb)
                    cand.coordError = "Invalid historical section carrier";
                cand.section.rows.push_back({recKind, seq, {raw.begin(), raw.end()}});
                sections.push_back(std::move(cand));
                activeCapture = true;
                continue;
            }
            if (!activeCapture || sections.empty()) continue;
            auto &cand = sections.back();
            if (!digIsBlob || digView.size() != 32 || !validLowerHexDigest(digHex)) {
                if (cand.coordError.empty()) cand.coordError = "Invalid historical section digest";
            } else if (!seqValid) {
                if (cand.coordError.empty()) cand.coordError = "Invalid historical section sequence";
            } else if (rawCarrier != cand.rawCarrier) {
                if (cand.coordError.empty()) cand.coordError = "Historical section mixes carrier formats";
            }
            const auto body = decodeRecord(raw);
            collectSectionRowIds(recKind, body, cand.section.definedIds);
            cand.section.rows.push_back({recKind, seq, {raw.begin(), raw.end()}});
        }
    }

    const auto isHeld = [&](std::string_view target) { return coreHoldsTarget(core, target); };
    for (auto &cand : sections) {
        check();
        if (uncovered.empty()) break;
        bool coversNeeded = false;
        for (const auto &id : cand.section.definedIds) {
            if (uncovered.contains(id)) {
                coversNeeded = true;
                break;
            }
        }
        if (!coversNeeded) continue;
        if (!cand.coordError.empty())
            fail(CoreErrorCode::RecoveryRequired, cand.coordError);
        if (cand.section.carrier == Carrier::Mzt && !cand.section.rows.empty()
            && cand.section.rows.front().kind == Header) {
            auto hdr = decodeRecord(cand.section.rows.front().body);
            if (normalizeStoredHeaderDraft(hdr))
                cand.section.rows.front().body = encodeRecord(hdr);
        }
        validateHistoricalSection(cand.section.carrier, cand.section.playlistId, cand.section.rows, check,
            CoreErrorCode::RecoveryRequired, isHeld);
        for (const auto &id : cand.section.definedIds) uncovered.erase(id);
        selected.push_back(std::move(cand.section));
    }
    return selected;
}

CheckpointInventory::CheckpointInventory(std::uint64_t budget, bool everyBody)
    : db(openCheckpointScratch()), everyBody(everyBody)
{
    if (budget < 64 * 1024) fail(CoreErrorCode::ResourceRefused, "Checkpoint scratch limit is too small");
    const auto cacheKiB = std::clamp<std::uint64_t>(budget / 4096, 2048, 65536);
    db.exec(("PRAGMA journal_mode=OFF; PRAGMA synchronous=OFF; PRAGMA cache_size=-"
        + std::to_string(cacheKiB) + "; PRAGMA temp_store=FILE").c_str());
    const auto pages = budget / pragma(db, "PRAGMA page_size");
    db.exec(("PRAGMA max_page_count=" + std::to_string(pages)).c_str());
    db.exec(R"(
        CREATE TABLE fact_blob(blob_id INTEGER PRIMARY KEY, raw BLOB NOT NULL);
        CREATE TABLE fact(side INTEGER NOT NULL, kind INTEGER NOT NULL, key TEXT NOT NULL,
            ext TEXT NOT NULL, blob_id INTEGER NOT NULL, digest BLOB NOT NULL, PRIMARY KEY(side,kind,key)) WITHOUT ROWID;
        CREATE INDEX extension_order ON fact(side,ext,blob_id) WHERE kind=18;
        CREATE TABLE section(side INTEGER, id TEXT, kind INTEGER, seq INTEGER, pos TEXT, raw BLOB NOT NULL,
            UNIQUE(side,id,kind,seq,pos));
        CREATE TABLE archive_state(side INTEGER NOT NULL, playlist TEXT NOT NULL, retired INTEGER NOT NULL,
            count INTEGER NOT NULL, snapshot TEXT NOT NULL, generation TEXT NOT NULL,
            PRIMARY KEY(side,playlist)) WITHOUT ROWID;
        CREATE TABLE archive_row(side INTEGER NOT NULL, playlist TEXT NOT NULL, snapshot TEXT NOT NULL,
            record_kind TEXT NOT NULL, seq INTEGER NOT NULL, body BLOB NOT NULL, raw BLOB NOT NULL,
            UNIQUE(side,playlist,snapshot,record_kind,seq,body));
        CREATE TABLE emit_archive_ext(ext TEXT NOT NULL, raw BLOB NOT NULL,
            PRIMARY KEY(ext,raw)) WITHOUT ROWID;
        CREATE TABLE queue_hint(side INTEGER NOT NULL, playlist TEXT NOT NULL, occurrence TEXT NOT NULL,
            segment INTEGER NOT NULL, hints BLOB NOT NULL, PRIMARY KEY(side,playlist,occurrence)) WITHOUT ROWID;
        CREATE TABLE changed(id TEXT PRIMARY KEY) WITHOUT ROWID;
        CREATE TABLE inventory(grouping TEXT, id TEXT, PRIMARY KEY(grouping,id)) WITHOUT ROWID;
        CREATE TABLE held_place(id TEXT PRIMARY KEY) WITHOUT ROWID;
        CREATE TABLE prev_place(id TEXT PRIMARY KEY) WITHOUT ROWID;
        CREATE TABLE archived_place(id TEXT PRIMARY KEY) WITHOUT ROWID;
        CREATE TABLE held_section_target(id TEXT PRIMARY KEY) WITHOUT ROWID;
        CREATE TABLE prev_section_target(id TEXT PRIMARY KEY) WITHOUT ROWID;
        CREATE TABLE held_track(id TEXT PRIMARY KEY) WITHOUT ROWID;
        CREATE TABLE archived_target(id TEXT PRIMARY KEY) WITHOUT ROWID;
        CREATE TABLE proposal_target(id TEXT PRIMARY KEY) WITHOUT ROWID;
        CREATE TABLE historical_target(id TEXT PRIMARY KEY) WITHOUT ROWID;
        CREATE TABLE rollover_historical_target(id TEXT PRIMARY KEY) WITHOUT ROWID;
        CREATE TABLE rollover_historical_ext(ext TEXT NOT NULL, raw BLOB NOT NULL,
            PRIMARY KEY(ext,raw)) WITHOUT ROWID;
        CREATE TABLE passage_section_target(id TEXT PRIMARY KEY) WITHOUT ROWID;
        CREATE TABLE passage_missing_target(detail TEXT PRIMARY KEY) WITHOUT ROWID;
        CREATE TABLE extension_target(key TEXT,target TEXT,kind INTEGER,PRIMARY KEY(key,target)) WITHOUT ROWID;
        CREATE INDEX extension_target_reverse ON extension_target(target,key);
        CREATE TABLE fact_section_subject(kind INTEGER NOT NULL, key TEXT NOT NULL, subject TEXT NOT NULL,
            PRIMARY KEY(kind,key)) WITHOUT ROWID;
        CREATE TABLE listen_place(id TEXT PRIMARY KEY, place TEXT NOT NULL) WITHOUT ROWID;
        CREATE TABLE prev_segment_digest(segment INTEGER PRIMARY KEY, digest TEXT NOT NULL) WITHOUT ROWID;
        CREATE TABLE prev_section_state(playlist TEXT NOT NULL, pos INTEGER NOT NULL, segment INTEGER NOT NULL,
            retired INTEGER NOT NULL, PRIMARY KEY(playlist,pos)) WITHOUT ROWID;
        CREATE TABLE prev_ancestor_section(section_id INTEGER PRIMARY KEY, playlist TEXT NOT NULL,
            segment INTEGER NOT NULL, retired INTEGER NOT NULL, header BLOB NOT NULL);
        CREATE INDEX prev_ancestor_section_playlist ON prev_ancestor_section(playlist,section_id DESC);
        CREATE TABLE prev_ancestor_row(section_id INTEGER NOT NULL, seq INTEGER NOT NULL,
            kind INTEGER NOT NULL, row_id TEXT NOT NULL, body BLOB NOT NULL,
            PRIMARY KEY(section_id,seq)) WITHOUT ROWID;
        CREATE TABLE prev_historical_ext(pos INTEGER PRIMARY KEY, segment INTEGER NOT NULL,
            playlist TEXT NOT NULL, digest TEXT NOT NULL, carrier INTEGER NOT NULL,
            record_kind INTEGER NOT NULL, seq INTEGER NOT NULL, body BLOB NOT NULL, raw BLOB NOT NULL);
        CREATE TABLE saved_segment_digest(segment INTEGER PRIMARY KEY, digest TEXT NOT NULL) WITHOUT ROWID;
        CREATE TABLE saved_ancestor_section(section_id INTEGER PRIMARY KEY, playlist TEXT NOT NULL,
            segment INTEGER NOT NULL, retired INTEGER NOT NULL, header BLOB NOT NULL);
        CREATE TABLE saved_ancestor_row(section_id INTEGER NOT NULL, seq INTEGER NOT NULL,
            kind INTEGER NOT NULL, row_id TEXT NOT NULL, body BLOB NOT NULL,
            PRIMARY KEY(section_id,seq)) WITHOUT ROWID;
        CREATE TABLE saved_historical_ext(pos INTEGER PRIMARY KEY, segment INTEGER NOT NULL,
            playlist TEXT NOT NULL, digest TEXT NOT NULL, carrier INTEGER NOT NULL,
            record_kind INTEGER NOT NULL, seq INTEGER NOT NULL, body BLOB NOT NULL, raw BLOB NOT NULL);
        CREATE TABLE prev_legacy_archive_row(pos INTEGER PRIMARY KEY, segment INTEGER NOT NULL,
            playlist TEXT NOT NULL, record_kind TEXT NOT NULL, seq INTEGER NOT NULL,
            body BLOB NOT NULL, raw BLOB NOT NULL);
        CREATE TABLE prev_track(id TEXT PRIMARY KEY) WITHOUT ROWID;
    )");
    // A held record that equals the last point shares its body, which is withheld
    // for most kinds. What a copy has to write is among the rest.
    if (!everyBody) db.exec("CREATE INDEX fact_body ON fact(side,kind,key) WHERE blob_id<>0");
    stmtFindFact = std::make_unique<Query>(db,
        "SELECT blob_id,digest FROM fact WHERE side=?1 AND kind=?2 AND key=?3");
    stmtInsertFactBlob = std::make_unique<Query>(db,
        "INSERT INTO fact_blob(raw) VALUES(?1)");
    stmtInsertFact = std::make_unique<Query>(db,
        "INSERT INTO fact(side,kind,key,ext,blob_id,digest) VALUES(?1,?2,?3,?4,?5,?6)");
    stmtSelectBlob = std::make_unique<Query>(db,
        "SELECT raw FROM fact_blob WHERE blob_id=?1");
    stmtUpdateFact = std::make_unique<Query>(db,
        "UPDATE fact SET blob_id=?1,digest=?2 WHERE side=?3 AND kind=?4 AND key=?5");
    stmtInsertSection = std::make_unique<Query>(db,
        "INSERT INTO section(side,id,kind,seq,pos,raw) VALUES(?1,?2,?3,?4,?5,?6)");
    stmtInsertFactSectionSubject = std::make_unique<Query>(db,
        "INSERT OR IGNORE INTO fact_section_subject VALUES(?1,?2,?3)");
    stmtInsertListenPlace = std::make_unique<Query>(db,
        "INSERT OR IGNORE INTO listen_place VALUES(?1,?2)");
    stmtInsertExtTarget = std::make_unique<Query>(db,
        "INSERT OR IGNORE INTO extension_target VALUES(?1,?2,?3)");
    stmtInsertPrevPlace = std::make_unique<Query>(db,
        "INSERT OR IGNORE INTO prev_place VALUES(?1)");
    stmtInsertPrevSectionTarget = std::make_unique<Query>(db,
        "INSERT OR IGNORE INTO prev_section_target VALUES(?1)");
    stmtInsertPrevTrack = std::make_unique<Query>(db,
        "INSERT OR IGNORE INTO prev_track VALUES(?1)");
    stmtInsertInventory = std::make_unique<Query>(db,
        "INSERT OR IGNORE INTO inventory VALUES(?1,?2)");
    static_assert(rank(Ext) == 18 && rank(Section) == 19);
}

CheckpointInventory::~CheckpointInventory()
{
    stmtInsertInventory.reset();
    stmtInsertPrevTrack.reset();
    stmtInsertPrevSectionTarget.reset();
    stmtInsertPrevPlace.reset();
    stmtInsertExtTarget.reset();
    stmtInsertListenPlace.reset();
    stmtInsertFactSectionSubject.reset();
    stmtInsertSection.reset();
    stmtUpdateFact.reset();
    stmtSelectBlob.reset();
    stmtInsertFact.reset();
    stmtInsertFactBlob.reset();
    stmtFindFact.reset();
    if (db.get()) sqlite3_exec(db.get(), "PRAGMA shrink_memory", nullptr, nullptr, nullptr);
    db.close();
}

std::optional<CheckpointInventory::FactBody> CheckpointInventory::findFact(Side side, RecordKind kind, std::string_view key)
{
    QueryResetGuard guard{*stmtFindFact};
    stmtFindFact->bindInteger(1, side);
    stmtFindFact->bindInteger(2, rank(kind));
    stmtFindFact->bindText(3, key);
    if (!stmtFindFact->next()) return std::nullopt;
    const auto digest = stmtFindFact->bytes(1);
    return FactBody{stmtFindFact->integer(0), {digest.begin(), digest.end()}};
}

// The same fact shares one body between both sides exactly when its bytes agree.
// Only the other side of this fact is looked at. A search for equal bytes among
// all facts would read the scratch file in a random order.
//
// A body that the last point holds is only read again to merge a repeated record,
// for a new root, or for the place of a listen. The first two ask for every body.
CheckpointInventory::FactBody CheckpointInventory::factBody(Side side, RecordKind kind, std::string_view key,
    ByteView raw, Bytes digest)
{
    if (auto other = findFact(side == Held ? Previous : Held, kind, key); other && other->digest == digest)
        return std::move(*other);
    if (side == Previous && !everyBody && kind != Listen && kind != Ext) return {withheldBody, std::move(digest)};
    ++bodies;
    QueryResetGuard guard{*stmtInsertFactBlob};
    stmtInsertFactBlob->bindBytes(1, raw);
    if (stmtInsertFactBlob->next()) fail(CoreErrorCode::Storage, "Unexpected result from domain store write");
    return {db.inserted(), std::move(digest)};
}

void CheckpointInventory::replaceFact(Side side, RecordKind kind, std::string_view key, ByteView raw)
{
    const auto body = factBody(side, kind, key, raw, factDigest(raw));
    QueryResetGuard guard{*stmtUpdateFact};
    stmtUpdateFact->bindInteger(1, body.blob);
    stmtUpdateFact->bindBytes(2, body.digest);
    stmtUpdateFact->bindInteger(3, side);
    stmtUpdateFact->bindInteger(4, rank(kind));
    stmtUpdateFact->bindText(5, key);
    if (stmtUpdateFact->next()) fail(CoreErrorCode::Storage, "Unexpected result from domain store write");
}

void CheckpointInventory::upsertFact(Side side, RecordKind kind, std::string_view key, std::string_view ext,
    ByteView raw, ConflictPolicy policy)
{
    auto digest = factDigest(raw);
    const auto existing = findFact(side, kind, key);
    if (!existing) {
        const auto body = factBody(side, kind, key, raw, std::move(digest));
        QueryResetGuard guard{*stmtInsertFact};
        stmtInsertFact->bindInteger(1, side);
        stmtInsertFact->bindInteger(2, rank(kind));
        stmtInsertFact->bindText(3, key);
        stmtInsertFact->bindText(4, ext);
        stmtInsertFact->bindInteger(5, body.blob);
        stmtInsertFact->bindBytes(6, body.digest);
        if (stmtInsertFact->next()) fail(CoreErrorCode::Storage, "Unexpected result from domain store write");
        return;
    }
    if (existing->digest == digest) return;

    if (policy == ConflictPolicy::FailIfDifferent)
        fail(CoreErrorCode::Rejected, "Core and History disagree about the same holding");
    if (policy == ConflictPolicy::Overwrite) return replaceFact(side, kind, key, raw);

    if (existing->blob == withheldBody) throw BodyNeeded{};
    Value earlier;
    {
        QueryResetGuard guard{*stmtSelectBlob};
        stmtSelectBlob->bindInteger(1, existing->blob);
        if (!stmtSelectBlob->next()) fail(CoreErrorCode::Storage, "Conflicting checkpoint fact row disappeared");
        earlier = decodeRecord(stmtSelectBlob->bytes(0));
    }
    auto incoming = decodeRecord(raw);
    auto &held = *editMember(earlier, recordName(kind));
    auto &next = *editMember(incoming, recordName(kind));
    joinImmutableRecord(kind, held, next);
    replaceFact(side, kind, key, encodeNamed(kind, held));
}

void CheckpointInventory::shared(Side side, RecordKind kind, const Value &body, ByteView raw)
{
    const auto id = textMember(body, "id");
    std::string key(id);
    const auto extension = kind == Ext ? textMember(body, "kind") : std::string_view{};
    if (key.empty())
        key = items(member(body, "about")).empty() ? "." + std::string(extension) : "#" + hex(valueDigest(body));
    const auto policy = (side == Held && !id.empty()) ? ConflictPolicy::MergeImmutable : ConflictPolicy::Overwrite;
    upsertFact(side, kind, key, extension, raw, policy);
}

namespace {

Value privateExtension(std::string_view name, std::string_view owner, Value payload)
{
    auto archive = object();
    setMember(archive, "kind", stringValue(name));
    setMember(archive, "class", stringValue("private"));
    Value::Array about;
    about.push_back(stringValue(owner));
    setMember(archive, "about", Value{std::move(about)});
    setMember(archive, "value", std::move(payload));
    return archive;
}

} // namespace

void CheckpointInventory::archivePortable(std::string_view name, std::string_view owner, Value payload)
{
    auto archive = privateExtension(name, owner, std::move(payload));
    const auto raw = encodeNamed(Ext, archive);
    shared(Held, Ext, archive, raw);
}

void CheckpointInventory::collectPortable(const Database &core, std::string_view origin, const Check &check)
{
    const auto parseCarrier = [](std::string_view name) {
        if (name == "mzt") return Carrier::Mzt;
        if (name == "mhm") return Carrier::Mhm;
        if (name == "mlb") return Carrier::Mlb;
        fail(CoreErrorCode::RecoveryRequired, "Unknown portable passage carrier");
    };
    const auto inertExtById = loadInertExtensionsById(core, check);
    std::set<std::string> usedInertExtIds;
    std::set<std::pair<Carrier, std::string>> visitedExt;
    std::set<std::pair<Carrier, std::string>> visitedInertExt;
    const auto heldInCapture = [&](std::string_view target) -> bool {
        const auto kind = prefix(target);
        if (kind == "track") {
            return Query(core, R"(SELECT 1 FROM identity i JOIN track t ON t.track_rid=i.rid
                WHERE i.public_id=?1 LIMIT 1)", target).next();
        }
        if (kind == "playlist") {
            return Query(db, "SELECT 1 FROM section WHERE side=0 AND id=?1 AND kind=19 LIMIT 1", target).next();
        }
        if (kind == "ext") {
            return Query(core, R"(SELECT 1 FROM identity i JOIN record r USING(rid)
                WHERE i.public_id=?1 AND r.kind='ext' LIMIT 1)", target).next()
                || inertExtById.contains(std::string(target));
        }
        std::optional<RecordKind> recKind;
        try {
            recKind = recordKind(kind);
        } catch (const CodecError &) {
            return false;
        }
        return Query(db, "SELECT 1 FROM fact WHERE side=0 AND kind=?1 AND key=?2 LIMIT 1",
            rank(*recKind), target).next();
    };
    std::function<void(Carrier, const Value &)> checkPassageTargets = [&](Carrier format, const Value &extBody) {
        for (const auto &targetVal : items(member(extBody, "about"))) {
            check();
            const auto target = std::string(asText(targetVal));
            const auto kind = prefix(target);
            if (!carrierRequiresTarget(format, kind)) continue;
            if (oneOf(kind, "occurrence|version|revision|proposal|episode")) {
                write(db, "INSERT OR IGNORE INTO passage_section_target VALUES(?1)", target);
                continue;
            }
            if (kind == "ext") {
                bool found = false;
                Query extRow(core, R"(SELECT r.body FROM identity i JOIN record r USING(rid)
                    WHERE i.public_id=?1 AND r.kind='ext')", target);
                if (extRow.next()) {
                    found = true;
                    if (visitedExt.emplace(format, target).second)
                        checkPassageTargets(format, decodeRecord(extRow.bytes(0)));
                }
                const auto inertIt = inertExtById.find(target);
                if (inertIt != inertExtById.end() && !inertIt->second.empty()) {
                    found = true;
                    usedInertExtIds.insert(target);
                    if (visitedInertExt.emplace(format, target).second) {
                        for (const auto &inertEntry : inertIt->second) {
                            check();
                            Value inertBody;
                            (void)validateInertExtensionRecord(inertEntry, target, inertBody,
                                CoreErrorCode::RecoveryRequired);
                            checkPassageTargets(format, inertBody);
                        }
                    }
                }
                if (!found) {
                    write(db, "INSERT OR IGNORE INTO passage_missing_target VALUES(?1)",
                        "Cannot publish checkpoint losslessly. An extension targets an extension absent from the checkpoint");
                }
                continue;
            }
            if (kind == "playlist") {
                if (!Query(db, "SELECT 1 FROM section WHERE side=0 AND id=?1 AND kind=19 LIMIT 1", target).next())
                    write(db, "INSERT OR IGNORE INTO passage_missing_target VALUES(?1)",
                        "Cannot publish checkpoint losslessly. An extension targets a playlist absent from the checkpoint");
                continue;
            }
            if (kind == "track") {
                if (!Query(core, R"(SELECT 1 FROM identity i JOIN track t ON t.track_rid=i.rid
                        WHERE i.public_id=?1 LIMIT 1)", target).next())
                    write(db, "INSERT OR IGNORE INTO passage_missing_target VALUES(?1)",
                        "Cannot publish checkpoint losslessly. An extension targets a track absent from the checkpoint");
                continue;
            }
            std::optional<RecordKind> recKind;
            try {
                recKind = recordKind(kind);
            } catch (const CodecError &) {
                recKind.reset();
            }
            if (!recKind || !Query(db, "SELECT 1 FROM fact WHERE side=0 AND kind=?1 AND key=?2 LIMIT 1",
                    rank(*recKind), target).next())
                write(db, "INSERT OR IGNORE INTO passage_missing_target VALUES(?1)",
                    "Cannot publish checkpoint losslessly. An extension targets a record absent from the checkpoint");
        }
    };

    std::map<std::string, Bytes> passageExtById;
    Query passages(core, R"(SELECT p.digest,lower(hex(p.digest)),s.carrier,s.scope,p.seq,p.body,s.digest
        FROM ops_portable_extension_source p
        LEFT JOIN ops_portable_scope s USING(digest)
        ORDER BY p.digest,p.seq)");
    while (passages.next()) {
        check();
        const auto digHex = std::string(passages.text(1));
        if (passages.type(0) != SQLITE_BLOB || passages.bytes(0).size() != 32 || !validLowerHexDigest(digHex))
            fail(CoreErrorCode::RecoveryRequired, "Invalid scoped portable passage digest");
        if (passages.null(6) || passages.type(2) != SQLITE_TEXT || passages.type(3) != SQLITE_BLOB)
            fail(CoreErrorCode::RecoveryRequired, "Scoped portable passage is missing its source scope");
        const auto carrierName = passages.text(2);
        const auto passageCarrier = parseCarrier(carrierName);
        if (passages.type(4) != SQLITE_INTEGER)
            fail(CoreErrorCode::RecoveryRequired, "Invalid scoped portable passage sequence");
        if (passages.type(5) != SQLITE_BLOB)
            fail(CoreErrorCode::RecoveryRequired, "Invalid scoped portable passage body");
        const auto seq = passages.integer(4);
        Value scopeVal, passageBody;
        try {
            scopeVal = decodeRecord(passages.bytes(3));
            passageBody = decodeRecord(passages.bytes(5));
        } catch (const CodecError &error) {
            fail(CoreErrorCode::RecoveryRequired, std::string("Invalid scoped portable passage: ") + error.what());
        }
        validateRecoveryPassageFields(passageCarrier, seq, scopeVal, passageBody, CoreErrorCode::RecoveryRequired);
        if (const auto extId = textMember(passageBody, "id"); !extId.empty()) {
            const auto key = std::string(extId);
            const auto passRaw = encodeRecord(passageBody);
            auto [passIt, passInserted] = passageExtById.try_emplace(key, passRaw);
            if (!passInserted && passIt->second != passRaw) {
                try {
                    auto earlier = decodeRecord(passIt->second);
                    auto incoming = decodeRecord(passRaw);
                    joinImmutableRecord(Ext, earlier, incoming);
                    passIt->second = encodeRecord(earlier);
                } catch (const CodecError &error) {
                    fail(CoreErrorCode::RecoveryRequired,
                        std::string("Contradictory recovery passage extension: ") + error.what());
                }
            }
            Query wireExt(core, R"(SELECT r.body FROM identity i JOIN record r USING(rid)
                WHERE i.public_id=?1 AND r.kind='ext')", key);
            if (wireExt.next() && !std::ranges::equal(wireExt.bytes(0), ByteView(passIt->second))) {
                try {
                    auto held = decodeRecord(wireExt.bytes(0));
                    auto incoming = decodeRecord(passIt->second);
                    joinImmutableRecord(Ext, held, incoming);
                } catch (const CodecError &error) {
                    fail(CoreErrorCode::RecoveryRequired,
                        std::string("Contradictory recovery passage extension: ") + error.what());
                }
            }
            visitedExt.emplace(passageCarrier, key);
        }
        auto value = object();
        setMember(value, "digest", stringValue(digHex));
        setMember(value, "carrier", stringValue(carrierName));
        setMember(value, "scope", std::move(scopeVal));
        setMember(value, "sequence", signedNumber(seq));
        checkPassageTargets(passageCarrier, passageBody);
        setMember(value, "body", std::move(passageBody));
        archivePortable("org.muzaiten.recovery-portable-passage/1", origin, std::move(value));
    }

    for (const auto &extId : usedInertExtIds) {
        check();
        for (const auto &inert : inertExtById.at(extId)) {
            check();
            Value inertBody;
            const auto format = validateInertExtensionRecord(inert, extId, inertBody,
                CoreErrorCode::RecoveryRequired);
            auto value = object();
            setMember(value, "digest", stringValue(inert.digestHex));
            setMember(value, "carrier", stringValue(strictCarrierName(format, true)));
            setMember(value, "sequence", signedNumber(inert.seq));
            setMember(value, "body", std::move(inertBody));
            archivePortable(checkpointInertExtensionKind, origin, std::move(value));
        }
    }

    if (Query(core, R"(SELECT 1 FROM ops_portable_proposal_record r
            WHERE NOT EXISTS(SELECT 1 FROM ops_portable_proposal p
                WHERE p.playlist_rid=r.playlist_rid AND p.digest=r.digest) LIMIT 1)").next())
        fail(CoreErrorCode::RecoveryRequired, "Portable order proposal record has no proposal header");
    if (Query(core, R"(SELECT 1 FROM ops_portable_proposal_carrier c
            WHERE NOT EXISTS(SELECT 1 FROM ops_portable_proposal p
                WHERE p.playlist_rid=c.playlist_rid AND p.digest=c.digest) LIMIT 1)").next())
        fail(CoreErrorCode::RecoveryRequired, "Portable order proposal carrier has no proposal header");
    if (Query(core, R"(SELECT 1 FROM ops_portable_proposal_segment g
            WHERE NOT EXISTS(SELECT 1 FROM ops_portable_proposal p
                WHERE p.playlist_rid=g.playlist_rid AND p.digest=g.digest) LIMIT 1)").next())
        fail(CoreErrorCode::RecoveryRequired, "Portable order proposal segment has no proposal header");

    Query proposals(core, R"(SELECT i.public_id,lower(hex(p.digest)),p.header,p.retired,c.carrier,p.playlist_rid,
            p.digest,CASE WHEN g.segment IS NOT NULL THEN lower(hex(g.segment)) END,pl.kind,g.segment
        FROM ops_portable_proposal p LEFT JOIN identity i ON i.rid=p.playlist_rid
        LEFT JOIN playlist pl ON pl.playlist_rid=p.playlist_rid
        LEFT JOIN ops_portable_proposal_carrier c USING(playlist_rid,digest)
        LEFT JOIN ops_portable_proposal_segment g USING(playlist_rid,digest))");
    while (proposals.next()) {
        check();
        if (proposals.null(0) || proposals.null(8))
            fail(CoreErrorCode::RecoveryRequired, "Portable order proposal has no held playlist");
        const auto playlistId = std::string(proposals.text(0));
        const auto digestHex = std::string(proposals.text(1));
        if (proposals.type(6) != SQLITE_BLOB || proposals.bytes(6).size() != 32 || !validLowerHexDigest(digestHex))
            fail(CoreErrorCode::RecoveryRequired, "Invalid portable order proposal digest");
        const bool retired = proposals.integer(3) != 0;
        if (proposals.null(4) || proposals.type(4) != SQLITE_INTEGER)
            fail(CoreErrorCode::RecoveryRequired, "Portable order proposal has no valid source carrier");
        const auto carrier = strictCarrierValue(proposals.integer(4), false, CoreErrorCode::RecoveryRequired);
        if (!proposals.null(7)
            && (proposals.type(9) != SQLITE_BLOB || proposals.bytes(9).size() != 32
                || !validLowerHexDigest(proposals.text(7))))
            fail(CoreErrorCode::RecoveryRequired, "Invalid portable order proposal segment digest");
        auto headerBody = decodeRecord(proposals.bytes(2));
        normalizeStoredHeaderDraft(headerBody);
        const auto plKind = std::string(proposals.text(8));

        std::vector<HistoricalSectionRow> orderedRows;
        {
            Query rows(core, R"(SELECT kind,seq,body FROM ops_portable_proposal_record WHERE playlist_rid=?1 AND digest=?2
                ORDER BY seq)", proposals.integer(5), proposals.bytes(6));
            while (rows.next()) {
                check();
                const auto raw = rows.bytes(2);
                orderedRows.push_back({recordKind(rows.text(0)), rows.integer(1), {raw.begin(), raw.end()}});
            }
        }
        validatePortableProposal(carrier, playlistId, plKind, headerBody, retired, orderedRows,
            check, CoreErrorCode::RecoveryRequired, heldInCapture);

        auto header = object();
        setMember(header, "digest", stringValue(digestHex));
        setMember(header, "record", stringValue("header"));
        setMember(header, "sequence", signedNumber(-1));
        setMember(header, "body", std::move(headerBody));
        setMember(header, "retired", Value{retired});
        setMember(header, "carrier", stringValue(strictCarrierName(carrier, false)));
        if (!proposals.null(7))
            setMember(header, "segment", stringValue(proposals.text(7)));
        constexpr auto proposalKind = "org.muzaiten.recovery-portable-order-proposal/1";
        archivePortable(proposalKind, playlistId, std::move(header));

        for (const auto &entry : orderedRows) {
            check();
            auto recBody = decodeRecord(entry.body);
            if (entry.kind == Occurrence || entry.kind == Former || entry.kind == Version
                || entry.kind == Revision || entry.kind == Proposal) {
                if (const auto recId = textMember(recBody, "id"); !recId.empty())
                    write(db, "INSERT OR IGNORE INTO proposal_target VALUES(?1)", recId);
            } else if (entry.kind == Trace) {
                for (const auto &episode : items(member(recBody, "episodes"))) {
                    if (const auto epId = textMember(episode, "id"); !epId.empty())
                        write(db, "INSERT OR IGNORE INTO proposal_target VALUES(?1)", epId);
                }
            }
            auto value = object();
            setMember(value, "digest", stringValue(digestHex));
            setMember(value, "record", stringValue(recordName(entry.kind)));
            setMember(value, "sequence", signedNumber(entry.seq));
            setMember(value, "body", std::move(recBody));
            archivePortable(proposalKind, playlistId, std::move(value));
        }
    }

    // Preserve superseded historical section contexts from ops_portable_inert
    // whenever a surviving portable extension passage targets a section record
    // not covered by live sections, archived snapshots, or portable proposals.
    std::set<std::string> uncovered;
    {
        Query missing(db, R"(SELECT p.id FROM passage_section_target p
            WHERE NOT EXISTS(SELECT 1 FROM held_place pl WHERE pl.id=p.id)
              AND NOT EXISTS(SELECT 1 FROM held_section_target st WHERE st.id=p.id)
              AND NOT EXISTS(SELECT 1 FROM archived_target at WHERE at.id=p.id)
              AND NOT EXISTS(SELECT 1 FROM proposal_target pt WHERE pt.id=p.id))");
        while (missing.next()) {
            check();
            uncovered.emplace(missing.text(0));
        }
    }
    for (const auto &sec : collectProtectedHistoricalSections(core, std::move(uncovered), check)) {
        check();
        for (const auto &row : sec.rows) {
            check();
            auto value = object();
            setMember(value, "digest", stringValue(sec.digestHex));
            setMember(value, "carrier", stringValue(strictCarrierName(sec.carrier, false)));
            setMember(value, "record", stringValue(recordName(row.kind)));
            setMember(value, "sequence", signedNumber(row.seq));
            setMember(value, "body", decodeRecord(row.body));
            archivePortable(checkpointHistoricalSectionKind, sec.playlistId, std::move(value));
        }
        for (const auto &id : sec.definedIds)
            write(db, "INSERT OR IGNORE INTO historical_target VALUES(?1)", id);
    }
}

void CheckpointInventory::recordArchiveSnapshot(std::string_view playlist, bool retired,
    const std::vector<ArchiveSnapshotRow> &rows)
{
    const auto snapshot = archiveSnapshotDigest(rows);
    write(db, "INSERT OR REPLACE INTO archive_state VALUES(?1,?2,?3,?4,?5,'')",
        Held, playlist, RowId(retired ? 1 : 0), static_cast<RowId>(rows.size()), snapshot);
    for (const auto &row : rows) {
        const auto raw = encodeArchiveRow(playlist, snapshot, row.kind, row.seq, row.body);
        write(db, "INSERT OR IGNORE INTO archive_row VALUES(?1,?2,?3,?4,?5,?6,?7)",
            Held, playlist, snapshot, recordName(row.kind), row.seq, ByteView(row.body), ByteView(raw));
    }
}

void CheckpointInventory::holding(RecordKind kind, std::string_view id, ByteView body)
{
    if (kind <= Header || kind >= Section) fail(CoreErrorCode::Rejected, "Non-portable holding in checkpoint source");
    const auto wrapCanonical = [&](RecordKind k, ByteView payload) -> ByteView {
        const auto &pfx = namedPrefix(k);
        rawBuf.clear();
        rawBuf.reserve(pfx.size() + payload.size());
        rawBuf.insert(rawBuf.end(), pfx.begin(), pfx.end());
        rawBuf.insert(rawBuf.end(), payload.begin(), payload.end());
        return rawBuf;
    };
    if (kind != Ext && kind != Evidence) {
        // Store bodies are canonical. Prefix the one-entry named map without
        // allocating a value tree for every native record.
        ByteView raw;
        Bytes encoded;
        if (kind == Listen && containsBytes(body, "occurrence")) {
            auto listen = decodeRecord(body);
            const auto place = textMember(listen, "occurrence");
            if (!place.empty()) {
                QueryResetGuard guard{*stmtInsertListenPlace};
                stmtInsertListenPlace->bindText(1, id);
                stmtInsertListenPlace->bindText(2, place);
                if (stmtInsertListenPlace->next())
                    fail(CoreErrorCode::Storage, "Unexpected result from domain store write");
            }
            encoded = encodeNamed(kind, listen);
            raw = encoded;
        } else {
            raw = wrapCanonical(kind, body);
        }
        if (kind == Annotation && hasSectionSubjectHint(body)) {
            const auto ann = decodeRecord(body);
            if (const auto subject = textMember(ann, "subject");
                oneOf(prefix(subject), "occurrence|version|revision|proposal|episode")) {
                QueryResetGuard guard{*stmtInsertFactSectionSubject};
                stmtInsertFactSectionSubject->bindInteger(1, rank(Annotation));
                stmtInsertFactSectionSubject->bindText(2, id);
                stmtInsertFactSectionSubject->bindText(3, subject);
                if (stmtInsertFactSectionSubject->next())
                    fail(CoreErrorCode::Storage, "Unexpected result from domain store write");
            }
        }
        upsertFact(Held, kind, id, {}, raw, ConflictPolicy::FailIfDifferent);
        return;
    }
    if (kind == Evidence && !id.empty()
        && !containsBytes(body, "org.muzaiten.delivery-obligation/1")
        && !hasSectionSubjectHint(body)) {
        upsertFact(Held, Evidence, id, {}, wrapCanonical(Evidence, body), ConflictPolicy::MergeImmutable);
        return;
    }
    auto value = decodeRecord(body);
    if (kind == Evidence) {
        if (delivery(value)) return;
        if (const auto subject = textMember(value, "subject");
            oneOf(prefix(subject), "occurrence|version|revision|proposal|episode")) {
            QueryResetGuard guard{*stmtInsertFactSectionSubject};
            stmtInsertFactSectionSubject->bindInteger(1, rank(Evidence));
            stmtInsertFactSectionSubject->bindText(2, id);
            stmtInsertFactSectionSubject->bindText(3, subject);
            if (stmtInsertFactSectionSubject->next())
                fail(CoreErrorCode::Storage, "Unexpected result from domain store write");
        }
    }
    if (kind == Ext) {
        if (textMember(value, "kind") == checkpointGenreSettingsKind) return;
        const auto key = id.empty() ? "#" + hex(valueDigest(value)) : std::string(id);
        for (const auto &target : items(member(value, "about"))) {
            const auto name = prefix(asText(target));
            const auto targetKind = (historyRecordKind(name) && name != "track") || name == "collection" || name == "member"
                ? recordKind(name) : Header;
            QueryResetGuard guard{*stmtInsertExtTarget};
            stmtInsertExtTarget->bindText(1, key);
            stmtInsertExtTarget->bindText(2, asText(target));
            stmtInsertExtTarget->bindInteger(3, rank(targetKind));
            if (stmtInsertExtTarget->next())
                fail(CoreErrorCode::Storage, "Unexpected result from domain store write");
        }
    }
    const auto raw = encodeNamed(kind, value);
    shared(Held, kind, value, raw);
}

void CheckpointInventory::section(Side side, std::string_view id, RecordKind kind, RowId seq,
    std::string_view order, ByteView raw)
{
    QueryResetGuard guard{*stmtInsertSection};
    stmtInsertSection->bindInteger(1, side);
    stmtInsertSection->bindText(2, id);
    stmtInsertSection->bindInteger(3, rank(kind));
    stmtInsertSection->bindInteger(4, seq);
    stmtInsertSection->bindText(5, order);
    stmtInsertSection->bindBytes(6, raw);
    if (stmtInsertSection->next()) fail(CoreErrorCode::Storage, "Unexpected result from domain store write");
}

void CheckpointInventory::collectSections(const Database &core, const Check &check)
{
    if (Query(core, R"(SELECT 1 FROM occurrence o
            WHERE NOT EXISTS(SELECT 1 FROM playlist p WHERE p.playlist_rid=o.playlist_rid)
               OR NOT EXISTS(SELECT 1 FROM identity i WHERE i.rid=o.occurrence_rid) LIMIT 1)").next())
        fail(CoreErrorCode::RecoveryRequired, "Playlist occurrence references a missing playlist or identity");
    const bool hasQueueHints = Query(core,
        "SELECT 1 FROM sqlite_master WHERE type='table' AND name='ops_queue_occurrence_hint'").next();
    Query sections(core, R"(SELECT p.playlist_rid,i.public_id,p.retired,p.header,
        q.role,q.queue_key,q.name,q.current_index,q.play_next_index,q.source_kind,q.source_playlist,
        q.source_name,q.saved_at,q.ring_seq,q.radio_session,p.kind
        FROM playlist p LEFT JOIN identity i ON i.rid=p.playlist_rid LEFT JOIN ops_queue_doc q USING(playlist_rid))");
    const auto isHeld = [&](std::string_view target) { return coreHoldsTarget(core, target); };
    while (sections.next()) {
        check();
        if (sections.null(1))
            fail(CoreErrorCode::RecoveryRequired, "Playlist row is missing its identity");
        const auto row = sections.integer(0);
        const auto id = sections.text(1);
        const bool retired = sections.integer(2);
        auto header = portableBundleSection(decodeRecord(sections.bytes(3)), retired);
        if (textMember(header, "kind") != sections.text(15))
            fail(CoreErrorCode::RecoveryRequired, "Playlist document kind disagrees with its header");
        if (textMember(header, "playlist") != id)
            fail(CoreErrorCode::RecoveryRequired, "Playlist document identity disagrees with its header");
        addQueueMetadata(header, sections);
        section(Held, id, Section, 0, {}, encodeNamed(Section, header));
        if (hasQueueHints && !sections.null(4)) {
            Query hintRows(core, R"(SELECT i.public_id,h.body FROM occurrence o
                JOIN ops_queue_occurrence_hint h ON h.occurrence_rid=o.occurrence_rid
                JOIN identity i ON i.rid=o.occurrence_rid
                WHERE o.playlist_rid=?1 ORDER BY i.public_id)", row);
            while (hintRows.next()) {
                check();
                const auto raw = hintRows.bytes(1);
                Value decoded;
                try {
                    decoded = decodeRecord(raw);
                } catch (const CodecError &error) {
                    fail(CoreErrorCode::RecoveryRequired,
                        std::string("Invalid queue occurrence hint: ") + error.what());
                }
                if (!get<Value::Map>(&decoded))
                    fail(CoreErrorCode::RecoveryRequired, "Queue occurrence hint must be a map");
                // Supplier identity is local state and never leaves the machine in recovery exports.
                // Keep account_display_mask so restored rows read fail-closed as Shared.
                eraseMember(decoded, "account_display_extension");
                eraseMember(decoded, "account_display_account");
                if (get<Value::Map>(&decoded)->empty()) continue;
                const auto encoded = encodeRecord(decoded);
                write(db, "INSERT INTO queue_hint VALUES(?1,?2,?3,0,?4)",
                    Held, id, hintRows.text(0), ByteView(encoded));
            }
        }

        std::vector<ArchiveSnapshotRow> archiveRows;
        if (retired) {
            Query places(core, R"(SELECT o.current,o.place,i.public_id,o.body
                FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid WHERE o.playlist_rid=?1
                ORDER BY o.current DESC,o.place,i.public_id)", row);
            while (places.next()) {
                check();
                const auto kind = places.integer(0) ? Occurrence : Former;
                const auto occId = places.text(2);
                const auto rawBody = places.bytes(3);
                Value body;
                try {
                    body = decodeRecord(rawBody);
                } catch (const CodecError &error) {
                    fail(CoreErrorCode::RecoveryRequired,
                        std::string("Invalid playlist occurrence body: ") + error.what());
                }
                if (occId.empty() || textMember(body, "id") != occId)
                    fail(CoreErrorCode::RecoveryRequired, "Playlist occurrence body disagrees with its identity");
                write(db, "INSERT OR IGNORE INTO archived_place VALUES(?1)", occId);
                write(db, "INSERT OR IGNORE INTO archived_target VALUES(?1)", occId);
                archiveRows.push_back({kind, places.null(1) ? RowId(-1) : places.integer(1),
                    {rawBody.begin(), rawBody.end()}});
            }
            Query revisions(core, "SELECT seq,kind,body,record_id FROM playlist_history WHERE playlist_rid=?1 ORDER BY seq", row);
            while (revisions.next()) {
                check();
                const auto kind = recordKind(revisions.text(1));
                if (kind < Version || kind > Binding)
                    fail(CoreErrorCode::Rejected, "Unrecognized checkpoint playlist control");
                if (!revisions.null(3))
                    write(db, "INSERT OR IGNORE INTO archived_target VALUES(?1)", revisions.text(3));
                const auto rawBody = revisions.bytes(2);
                if (kind == Trace) {
                    const auto body = decodeRecord(rawBody);
                    for (const auto &episode : items(member(body, "episodes")))
                        write(db, "INSERT OR IGNORE INTO archived_target VALUES(?1)", textMember(episode, "id"));
                }
                archiveRows.push_back({kind, revisions.integer(0), {rawBody.begin(), rawBody.end()}});
            }
        } else {
            const auto part = partitionActiveSectionRows(core, row, header, check);
            for (const auto &placeRow : part.wirePlaces) {
                write(db, "INSERT OR IGNORE INTO held_place VALUES(?1)", placeRow.id);
                auto body = decodeRecord(placeRow.body);
                section(Held, id, placeRow.kind, placeRow.seq,
                    placeRow.kind == Former ? std::string_view(placeRow.id) : std::string_view{},
                    encodeNamed(placeRow.kind, body));
            }
            for (const auto &formerRow : part.archivedFormers) {
                write(db, "INSERT OR IGNORE INTO archived_place VALUES(?1)", formerRow.id);
                write(db, "INSERT OR IGNORE INTO archived_target VALUES(?1)", formerRow.id);
                archiveRows.push_back({Former, -1, formerRow.body});
            }
            for (const auto &ctrlRow : part.wireControls) {
                auto body = decodeRecord(ctrlRow.body);
                if (!ctrlRow.id.empty())
                    write(db, "INSERT OR IGNORE INTO held_section_target VALUES(?1)", ctrlRow.id);
                if (ctrlRow.kind == Trace) {
                    for (const auto &episode : items(member(body, "episodes")))
                        write(db, "INSERT OR IGNORE INTO held_section_target VALUES(?1)", textMember(episode, "id"));
                }
                section(Held, id, ctrlRow.kind, ctrlRow.seq, {}, encodeNamed(ctrlRow.kind, body));
            }
        }
        sortArchiveSnapshotRows(archiveRows);
        std::vector<HistoricalSectionRow> unitRows;
        unitRows.reserve(archiveRows.size());
        for (const auto &entry : archiveRows)
            unitRows.push_back({entry.kind, entry.seq, entry.body});
        validateArchivedSectionRows(header, retired, unitRows, check, CoreErrorCode::RecoveryRequired, isHeld);
        recordArchiveSnapshot(id, retired, archiveRows);
    }
}

native::Json checkpointEventBodyJson(const native::Json &source)
{
    const auto safePath = [](const native::Json &entry) {
        if (!entry.is_string()) return false;
        const auto &path = entry.get_ref<const std::string &>();
        return path.starts_with('/') || path.starts_with("file:///");
    };
    const auto select = [](const native::Json &object, std::initializer_list<const char *> keys) {
        native::Json fields = native::Json::object();
        if (!object.is_object()) return fields;
        for (const auto *name : keys) {
            const auto it = object.find(name);
            if (it != object.end() && !it->is_object() && !it->is_array()) {
                fields[name] = *it;
            }
        }
        return fields;
    };
    auto body = select(source, {"started_at", "ended_at", "played_ms", "duration_ms", "completion", "outcome",
        "user_initiated", "source", "shuffle_mode", "previous_recording", "session_id", "occurred_at",
        "recording", "observed_recording", "occurrence", "was_radio_pick", "was_unheard", "radio_active",
        "session_kind", "exploration", "score", "include_imported"});
    if (const auto *previous = native::findField(source, "previous"); previous && safePath(*previous)) {
        body["previous"] = *previous;
    }
    if (const auto *paths = native::getArray(source, "paths")) {
        native::Json kept = native::Json::array();
        for (const auto &path : *paths) {
            if (safePath(path)) kept.push_back(path);
        }
        body["paths"] = std::move(kept);
    }
    if (const auto *track = native::getObject(source, "track")) {
        auto fields = select(*track, {"title", "artist", "albumArtist", "album", "date", "originalDate",
            "filename", "trackNumber", "trackTotal", "discNumber", "discTotal", "durationMs",
            "mbArtistId", "mbAlbumArtistId", "mbReleaseId", "mbReleaseGroupId", "mbRecordingId",
            "mbTrackId", "mbWorkId", "codec", "sampleRateHz", "bitrateKbps", "channels", "bitDepth",
            "recording", "file"});
        if (const auto *path = native::findField(*track, "path"); path && safePath(*path)) {
            fields["path"] = *path;
        }
        body["track"] = std::move(fields);
    }
    if (const auto *weights = native::getObject(source, "weights")) {
        native::Json kept = native::Json::object();
        for (auto it = weights->begin(); it != weights->end(); ++it) {
            if (it.value().is_number()) kept[it.key()] = it.value();
        }
        body["weights"] = std::move(kept);
    }
    if (const auto *components = native::getArray(source, "components")) {
        native::Json kept = native::Json::array();
        for (const auto &entry : *components) {
            if (entry.is_object()) kept.push_back(select(entry, {"name", "value"}));
        }
        body["components"] = std::move(kept);
    }
    return body;
}

void CheckpointInventory::collectRuntime(const Database &history, const Check &check)
{
    Query rows(history, R"(SELECT sequence,event_id,kind,body FROM history_runtime
        WHERE kind IN ('play-event/1','org.muzaiten.queue-removal/1','org.muzaiten.radio-pick/1',
            'org.muzaiten.forget-behavior/1') ORDER BY sequence)");
    while (rows.next()) {
        check();
        const auto bytes = rows.bytes(3);
        if (bytes.size() > CatalogueBatch::maxRecordBytes)
            fail(CoreErrorCode::ResourceRefused, "Checkpoint personal event exceeds its record budget");
        const auto original = native::parseJson(
            std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size()),
            CatalogueBatch::maxRecordBytes);
        if (!original || !original->is_object()) fail(CoreErrorCode::Rejected, "Invalid personal History event");
        const std::string json = native::dumpJson(checkpointEventBodyJson(*original));
        const auto eventId = stringValue(rows.text(1));
        auto value = object();
        setMember(value, "sequence", number(rows.integer(0)));
        setMember(value, "id", stringValue(rows.text(1)));
        setMember(value, "kind", stringValue(rows.text(2)));
        setMember(value, "json", Value{Bytes(json.begin(), json.end())});
        auto extension = object();
        setMember(extension, "kind", stringValue("org.muzaiten.recovery-event-" + hex(valueDigest(eventId)) + "/1"));
        setMember(extension, "class", stringValue("personal"));
        setMember(extension, "value", std::move(value));
        const auto raw = encodeNamed(Ext, extension);
        shared(Held, Ext, extension, raw);
    }
}

void CheckpointInventory::collectTrust(const Database &core, const Check &check)
{
    Query rows(core, R"(SELECT i.public_id,t.basis FROM principal_trust t LEFT JOIN identity i ON t.origin_rid=i.rid
        ORDER BY i.public_id,t.basis LIMIT 16385)");
    Value::Array entries;
    while (rows.next()) {
        check();
        if (rows.null(0))
            fail(CoreErrorCode::RecoveryRequired, "Principal trust row is missing its origin identity");
        if (entries.size() == 16384) fail(CoreErrorCode::ResourceRefused, "Checkpoint trust inventory is too large");
        entries.emplace_back(Value::Array{});
        auto &pair = std::get<Value::Array>(entries.back().data);
        pair.push_back(stringValue(rows.text(0)));
        pair.push_back(stringValue(rows.text(1)));
    }
    auto data = object();
    setMember(data, "kind", stringValue("org.muzaiten.recovery-trust/1"));
    setMember(data, "class", stringValue("private"));
    setMember(data, "value", Value{std::move(entries)});
    const auto raw = encodeNamed(Ext, data);
    shared(Held, Ext, data, raw);
}

void CheckpointInventory::identify(const PairedRead &read, CheckpointManifest &manifest)
{
    if (!read.cut.complete()) {
        const auto &cut = read.cut;
        fail(CoreErrorCode::RecoveryRequired, "Paired checkpoint cut is incomplete (Core "
            + std::to_string(cut.coreFrontier) + ", History " + std::to_string(cut.historyFrontier)
            + ", admitted " + std::to_string(cut.admitted) + ", settled " + std::to_string(cut.settled)
            + ", applied " + std::to_string(cut.applied) + ", quarantined " + std::to_string(cut.quarantined) + ")");
    }
    const auto coreInstallation = checkedResult(read.core.installation());
    const auto historyInstallation = checkedResult(read.history.installation());
    manifest.lineage = {coreInstallation.localGeneration, coreInstallation.writerOrigin, historyInstallation.writerOrigin};
    if (coreInstallation.listener != historyInstallation.listener)
        fail(CoreErrorCode::RecoveryRequired, "Paired stores disagree about the local listener");
    manifest.localListener = coreInstallation.listener;
}

std::function<void()> CheckpointInventory::pinnedCheck(const PairedRead &read, const CheckpointLimits &limits,
    CheckpointMetrics &metrics, const std::function<bool()> &cancelled)
{
    const auto wal = [](const auto &store) {
        return std::string(sqlite3_db_filename(PairProtocol::sql(store).get(), "main")) + "-wal";
    };
    if (!read.timing.walAtPin) fail(CoreErrorCode::Storage, "Checkpoint WAL baseline is unavailable");
    return [&limits, &metrics, &cancelled, coreWal = wal(read.core), historyWal = wal(read.history),
        baseline = *read.timing.walAtPin, deadline = read.timing.pinStarted + limits.pinnedTime] {
        cancel(cancelled);
        const auto growth = [](auto now, auto before) { return now > before ? now - before : 0; };
        metrics.walGrowthBytes = std::max(metrics.walGrowthBytes,
            growth(walFileBytes(coreWal), baseline.core) + growth(walFileBytes(historyWal), baseline.history));
        if (metrics.walGrowthBytes > limits.walGrowthBytes)
            fail(CoreErrorCode::ResourceRefused, "Pinned checkpoint exceeded its WAL growth limit");
        if (Clock::now() >= deadline)
            fail(CoreErrorCode::ResourceRefused, "Pinned checkpoint exceeded its time limit");
    };
}

void CheckpointInventory::capture(const PairedRead &read, const CheckpointLimits &limits,
    CheckpointMetrics &metrics, const std::function<bool()> &cancelled)
{
    const auto coreOrigin = checkedResult(read.core.installation()).writerOrigin;
    const auto &core = PairProtocol::sql(read.core);
    const auto &history = PairProtocol::sql(read.history);
    const auto start = Clock::now();
    metrics.drain = std::chrono::duration_cast<std::chrono::milliseconds>(read.timing.drain);
    metrics.pin = std::chrono::duration_cast<std::chrono::milliseconds>(read.timing.pin);
    const Check check = pinnedCheck(read, limits, metrics, cancelled);
    ScanProgress coreProgress(core, check), historyProgress(history, check);
    try {
        check();
        Transaction tx(db);
        const auto records = [&](const Database &source, std::string_view sql) {
            Query rows(source, sql);
            unsigned batch = 0;
            while (rows.next()) {
                if (++batch % 256 == 0) check();
                if (rows.null(3))
                    fail(CoreErrorCode::RecoveryRequired, "Store holding is missing its identity row");
                holding(recordKind(rows.text(0)), rows.text(1), rows.bytes(2));
            }
        };
        records(core, R"(SELECT r.kind,i.public_id,r.body,i.rid FROM record r
            LEFT JOIN identity i ON i.rid=r.rid ORDER BY r.rid)");
        records(history, R"(SELECT r.kind,i.public_id,r.body,i.rid FROM history_record r
            LEFT JOIN history_identity i ON i.rid=r.rid ORDER BY r.rid)");
        Query recoveryTable(history, "SELECT 1 FROM sqlite_master WHERE name='history_recovery_occurrence'");
        if (recoveryTable.next()) {
            Query witnesses(history, "SELECT listen,occurrence FROM history_recovery_occurrence ORDER BY listen");
            while (witnesses.next()) {
                check();
                const auto listenId = witnesses.text(0);
                const auto occId = witnesses.text(1);
                checkCheckpointIdentity(listenId, "listen", CoreErrorCode::RecoveryRequired);
                checkCheckpointIdentity(occId, "occurrence", CoreErrorCode::RecoveryRequired);
                Query existing(db, "SELECT place FROM listen_place WHERE id=?1", listenId);
                if (existing.next() && existing.text(0) != occId)
                    fail(CoreErrorCode::RecoveryRequired, "A listen has contradictory occurrence witnesses");
                write(db, "INSERT OR IGNORE INTO listen_place VALUES(?1,?2)", listenId, occId);
                auto fallback = occurrenceFallback(listenId, occId);
                shared(Held, Ext, fallback, encodeNamed(Ext, fallback));
            }
        }
        collectSections(core, check);
        {
            Query allTracks(core, R"(SELECT i.public_id FROM track t JOIN identity i ON i.rid=t.track_rid)");
            while (allTracks.next()) {
                check();
                write(db, "INSERT OR IGNORE INTO held_track VALUES(?1)", allTracks.text(0));
            }
        }
        collectPortable(core, coreOrigin, check);
        Query tracks(core, R"(SELECT DISTINCT i.public_id FROM ext_about a CROSS JOIN track t ON t.track_rid=a.target_rid
            CROSS JOIN identity i ON i.rid=t.track_rid)");
        while (tracks.next()) {
            check();
            write(db, "INSERT OR IGNORE INTO held_section_target VALUES(?1)", tracks.text(0));
        }
        collectTrust(core, check);
        if (auto settings = checkpointGenreSettings(core))
            shared(Held, Ext, *settings, encodeNamed(Ext, *settings));
        collectRuntime(history, check);
        tx.commit();
        metrics.scratchBytes = bytes();
        metrics.storedBodies = bodies;
        check();
    } catch (...) {
        if (coreProgress.failure) std::rethrow_exception(coreProgress.failure);
        if (historyProgress.failure) std::rethrow_exception(historyProgress.failure);
        throw;
    }
    const auto finished = Clock::now();
    metrics.materialize = std::chrono::duration_cast<std::chrono::milliseconds>(finished - start);
    metrics.snapshot = std::chrono::duration_cast<std::chrono::milliseconds>(finished - read.timing.pinStarted);
}

std::uint64_t CheckpointInventory::bytes() const
{
    return std::uint64_t(pragma(db, "PRAGMA page_count")) * pragma(db, "PRAGMA page_size");
}

void CheckpointInventory::replay(const std::function<void(RecordVisitor &)> &read)
{
    Transaction tx(db);
    read(*this);
    tx.commit();
}

void CheckpointInventory::resetPrevious()
{
    Transaction tx(db);
    db.exec(R"(DELETE FROM fact WHERE side=1; DELETE FROM section WHERE side=1;
        DELETE FROM archive_state WHERE side=1; DELETE FROM archive_row WHERE side=1;
        DELETE FROM queue_hint WHERE side=1; DELETE FROM changed;
        DELETE FROM prev_place; DELETE FROM prev_section_target;
        DELETE FROM prev_segment_digest; DELETE FROM prev_section_state;
        DELETE FROM prev_ancestor_section; DELETE FROM prev_ancestor_row;
        DELETE FROM prev_historical_ext; DELETE FROM rollover_historical_ext;
        DELETE FROM rollover_historical_target;
        DELETE FROM prev_legacy_archive_row; DELETE FROM prev_track;)");
    tx.commit();
    previousSection.clear();
    previousSectionKinds.clear();
    previousSegmentArchiveManifests.clear();
    previousHintsOversized = false;
    previousSeq = 0;
    previousSegment = 0;
    previousSectionId = 0;
    previousSectionRowSeq = 0;
    previousStatePos = 0;
    previousLegacyArchivePos = 0;
    previousHistoricalExtPos = 0;
}

void CheckpointInventory::snapshotPriorAncestors()
{
    Transaction tx(db);
    db.exec(R"(
        DELETE FROM saved_segment_digest;
        DELETE FROM saved_ancestor_section;
        DELETE FROM saved_ancestor_row;
        DELETE FROM saved_historical_ext;
        INSERT INTO saved_segment_digest SELECT segment,digest FROM prev_segment_digest;
        INSERT INTO saved_ancestor_section SELECT section_id,playlist,segment,retired,header FROM prev_ancestor_section;
        INSERT INTO saved_ancestor_row SELECT section_id,seq,kind,row_id,body FROM prev_ancestor_row;
        INSERT INTO saved_historical_ext SELECT pos,segment,playlist,digest,carrier,record_kind,seq,body,raw FROM prev_historical_ext;
    )");
    tx.commit();
}

void CheckpointInventory::begin(Carrier)
{
    ++previousSegment;
    previousSection.clear();
    previousSegmentArchiveManifests.clear();
    previousSectionRowSeq = 0;
}

void CheckpointInventory::finish(const Digest &digest)
{
    write(db, "INSERT OR REPLACE INTO prev_segment_digest VALUES(?1,?2)", previousSegment, hex(digest));
}

void CheckpointInventory::record(Carrier, RecordKind kind, const Value &body, ByteView raw)
{
    if (kind == Header || kind == Trailer) return;
    if (kind == Occurrence || kind == Former) {
        QueryResetGuard guard{*stmtInsertPrevPlace};
        stmtInsertPrevPlace->bindText(1, textMember(body, "id"));
        if (stmtInsertPrevPlace->next()) fail(CoreErrorCode::Storage, "Unexpected result from domain store write");
    }
    if (kind == Version || kind == Revision || kind == Proposal) {
        if (const auto id = textMember(body, "id"); !id.empty()) {
            QueryResetGuard guard{*stmtInsertPrevSectionTarget};
            stmtInsertPrevSectionTarget->bindText(1, id);
            if (stmtInsertPrevSectionTarget->next())
                fail(CoreErrorCode::Storage, "Unexpected result from domain store write");
        }
    }
    if (kind == Trace) {
        for (const auto &episode : items(member(body, "episodes"))) {
            if (const auto id = textMember(episode, "id"); !id.empty()) {
                QueryResetGuard guard{*stmtInsertPrevSectionTarget};
                stmtInsertPrevSectionTarget->bindText(1, id);
                if (stmtInsertPrevSectionTarget->next())
                    fail(CoreErrorCode::Storage, "Unexpected result from domain store write");
            }
        }
    }
    if (kind == Section) {
        previousSection = textMember(body, "playlist");
        const auto secKind = std::string(textMember(body, "kind"));
        if (previousSection.empty() || secKind.empty())
            fail(CoreErrorCode::RecoveryRequired, "Checkpoint section is missing its playlist identity or kind");
        const auto [kindIt, kindInserted] = previousSectionKinds.try_emplace(previousSection, secKind);
        if (!kindInserted && kindIt->second != secKind)
            fail(CoreErrorCode::RecoveryRequired, "Checkpoint chain changes playlist document kind");
        previousSeq = 0;
        const auto *retiredFlag = get<bool>(member(body, "retired"));
        const RowId retired = (retiredFlag && *retiredFlag) ? 1 : 0;
        const auto encodedBody = encodeRecord(body);
        write(db, "INSERT INTO prev_section_state VALUES(?1,?2,?3,?4)",
            previousSection, ++previousStatePos, previousSegment, retired);
        write(db, "INSERT INTO prev_ancestor_section VALUES(?1,?2,?3,?4,?5)",
            ++previousSectionId, previousSection, previousSegment, retired, ByteView(encodedBody));
        previousSectionRowSeq = 0;
        write(db, "DELETE FROM section WHERE side=?1 AND id=?2", Previous, previousSection);
    }
    if (!previousSection.empty()) {
        if (kind != Section) {
            const auto encodedBody = encodeRecord(body);
            const auto rowId = (kind == Occurrence || kind == Former || kind == Version
                || kind == Revision || kind == Proposal) ? textMember(body, "id") : std::string_view{};
            write(db, "INSERT INTO prev_ancestor_row VALUES(?1,?2,?3,?4,?5)",
                previousSectionId, previousSectionRowSeq++, rank(kind), rowId, ByteView(encodedBody));
        }
        // Use the wire order within each section record kind. Current and
        // former occurrences must keep their coordinates for the controls.
        section(Previous, previousSection, kind, previousSeq++, {}, raw);
    } else {
        if (kind == Release) {
            for (const auto &medium : items(member(body, "media"))) {
                for (const auto &track : items(member(medium, "tracks"))) {
                    if (const auto tid = textMember(track, "id"); !tid.empty()) {
                        QueryResetGuard guard{*stmtInsertPrevTrack};
                        stmtInsertPrevTrack->bindText(1, tid);
                        if (stmtInsertPrevTrack->next())
                            fail(CoreErrorCode::Storage, "Unexpected result from domain store write");
                    }
                }
            }
        }
        if (kind == Ext) {
            const auto extKind = textMember(body, "kind");
            if (extKind == checkpointArchiveManifestKind) {
                const auto parsed = validateArchiveManifest(body, CoreErrorCode::RecoveryRequired);
                if (!previousSegmentArchiveManifests.insert(parsed.playlist).second)
                    fail(CoreErrorCode::RecoveryRequired, "Duplicate archived section manifest in segment");
                write(db, "INSERT OR REPLACE INTO archive_state VALUES(?1,?2,?3,?4,?5,?6)",
                    Previous, parsed.playlist, RowId(parsed.retired ? 1 : 0), RowId(parsed.count),
                    parsed.snapshot, parsed.generation);
                return;
            }
            if (extKind == checkpointArchiveRowKind) {
                std::string playlist;
                std::optional<std::string> snapshot;
                RecordKind recKind = Ext;
                RowId seq = 0;
                Bytes rowBody;
                validateArchiveRowFields(body, playlist, snapshot, recKind, seq, rowBody,
                    CoreErrorCode::RecoveryRequired);
                const auto recName = recordName(recKind);
                write(db, "INSERT OR IGNORE INTO archive_row VALUES(?1,?2,?3,?4,?5,?6,?7)",
                    Previous, playlist, snapshot ? std::string_view(*snapshot) : std::string_view{},
                    recName, seq, ByteView(rowBody), raw);
                if (!snapshot) {
                    write(db, "INSERT INTO prev_legacy_archive_row VALUES(?1,?2,?3,?4,?5,?6,?7)",
                        ++previousLegacyArchivePos, previousSegment, playlist, recName, seq,
                        ByteView(rowBody), raw);
                }
                return;
            }
            if (extKind == checkpointQueueHintsKind) {
                recordQueueHints(body, raw);
                return;
            }
            if (extKind == checkpointHistoricalSectionKind) {
                const auto &about = items(member(body, "about"));
                const auto *payload = member(body, "value");
                const auto *recBody = payload ? member(*payload, "body") : nullptr;
                if (about.size() == 1 && payload && recBody && get<Value::Map>(recBody)
                    && textMember(body, "class") == "private") {
                    const auto dig = textMember(*payload, "digest");
                    const auto carrierName = textMember(*payload, "carrier");
                    const auto recName = textMember(*payload, "record");
                    if (validLowerHexDigest(dig) && (carrierName == "mzt" || carrierName == "mlb")) {
                        try {
                            const auto seq = integerField(*payload, "sequence");
                            const auto rk = recordKind(recName);
                            if (seq >= 0) {
                                const auto fmt = carrierName == "mzt" ? Carrier::Mzt : Carrier::Mlb;
                                const auto bodyRaw = encodeRecord(*recBody);
                                write(db, "INSERT INTO prev_historical_ext VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9)",
                                    ++previousHistoricalExtPos, previousSegment, asText(about[0]), dig,
                                    static_cast<RowId>(fmt), rank(rk), seq, ByteView(bodyRaw), raw);
                            }
                        } catch (const CodecError &) {
                        } catch (const Failure &) {
                        }
                    }
                }
            }
        }
        if (immutableRecord(kind)) {
            if (const auto id = textMember(body, "id"); !id.empty()) {
                const auto extension = kind == Ext ? textMember(body, "kind") : std::string_view{};
                upsertFact(Previous, kind, id, extension, raw, ConflictPolicy::MergeImmutable);
                return;
            }
        }
        shared(Previous, kind, body, raw);
    }
}

void CheckpointInventory::recordQueueHints(const Value &body, ByteView raw)
{
    if (raw.size() > CatalogueBatch::maxRecordBytes) previousHintsOversized = true;
    const auto &about = items(member(body, "about"));
    const auto *payload = member(body, "value");
    const auto *entries = payload ? get<Value::Map>(payload) : nullptr;
    if (about.size() != 1 || !entries)
        fail(CoreErrorCode::RecoveryRequired, "Invalid recovery queue hints");
    // The records of one segment are parts of one set, which replaces the set
    // of every earlier segment.
    const auto playlist = asText(about[0]);
    write(db, "DELETE FROM queue_hint WHERE side=?1 AND playlist=?2 AND segment<>?3",
        Previous, playlist, previousSegment);
    for (const auto &[key, value] : *entries) {
        const auto *occurrence = get<std::string>(&key);
        const auto *hints = get<Bytes>(&value);
        if (!occurrence || !hints)
            fail(CoreErrorCode::RecoveryRequired, "Invalid recovery queue hint entry");
        write(db, "INSERT OR REPLACE INTO queue_hint VALUES(?1,?2,?3,?4,?5)",
            Previous, playlist, *occurrence, previousSegment, ByteView(*hints));
    }
}

void CheckpointInventory::emitQueueHints(Side side, bool delta, const Check &check)
{
    const auto emit = [&](std::string_view playlist, Value entries) {
        auto archive = privateExtension(checkpointQueueHintsKind, playlist, std::move(entries));
        const auto raw = encodeNamed(Ext, archive);
        write(db, "INSERT OR IGNORE INTO emit_archive_ext VALUES(?1,?2)", checkpointQueueHintsKind, ByteView(raw));
    };
    Query playlists(db, R"(SELECT DISTINCT playlist FROM queue_hint
        WHERE side=?1 OR (?2 AND side=1) ORDER BY playlist)", side, RowId(delta));
    while (playlists.next()) {
        check();
        const auto playlist = std::string(playlists.text(0));
        if (delta && !Query(db, R"(
                SELECT 1 FROM queue_hint a WHERE a.side IN (0,1) AND a.playlist=?1 AND NOT EXISTS(
                    SELECT 1 FROM queue_hint b WHERE b.side=1-a.side AND b.playlist=a.playlist
                        AND b.occurrence=a.occurrence AND b.hints=a.hints) LIMIT 1)", playlist).next())
            continue;
        auto entries = object();
        std::size_t size = 0;
        Query rows(db, "SELECT occurrence,hints FROM queue_hint WHERE side=?1 AND playlist=?2 ORDER BY occurrence",
            side, playlist);
        while (rows.next()) {
            check();
            const auto hints = rows.bytes(1);
            const auto added = rows.text(0).size() + hints.size() + 16;
            if (size > 0 && size + added > maxQueueHintPartBytes) {
                emit(playlist, std::exchange(entries, object()));
                size = 0;
            }
            setMember(entries, rows.text(0), Value{Bytes(hints.begin(), hints.end())});
            size += added;
        }
        // An empty set still replaces the hints that an earlier segment holds.
        emit(playlist, std::move(entries));
    }
}

bool CheckpointInventory::requiresOccurrenceAncestor() const
{
    return Query(db, R"(SELECT 1 FROM listen_place link WHERE NOT EXISTS
        (SELECT 1 FROM held_place p WHERE p.id=link.place) LIMIT 1)").next();
}

void CheckpointInventory::pruneExtensions(const std::function<bool()> &cancelled)
{
    // Prune extensions whose targets are absent from both live holdings and any
    // replayed ancestor sections so retired-section targets remain protected.
    const Check check = [&] { cancel(cancelled); };
    check();
    ScanProgress progress(db, check);
    try {
        Transaction tx(db);
        db.exec(R"(DELETE FROM fact WHERE side=0 AND (kind,key) IN (
            SELECT s.kind,s.key FROM fact_section_subject s WHERE NOT EXISTS(SELECT 1 FROM held_place p WHERE p.id=s.subject)
                AND NOT EXISTS(SELECT 1 FROM prev_place p WHERE p.id=s.subject)
                AND NOT EXISTS(SELECT 1 FROM held_section_target t WHERE t.id=s.subject)
                AND NOT EXISTS(SELECT 1 FROM prev_section_target t WHERE t.id=s.subject)
        ))");
        db.exec(R"(WITH RECURSIVE missing(key) AS (
            SELECT e.key FROM extension_target e WHERE
                e.target NOT GLOB 'listener_*' AND e.target NOT GLOB 'origin_*'
                AND e.target NOT GLOB 'edit_*' AND e.target NOT GLOB 'run_*'
                AND NOT EXISTS(SELECT 1 FROM fact f WHERE f.side=0 AND f.kind=e.kind AND f.key=e.target)
                AND NOT EXISTS(SELECT 1 FROM section s WHERE s.side=0 AND s.id=e.target AND s.kind=19)
                AND NOT EXISTS(SELECT 1 FROM held_place p WHERE p.id=e.target)
                AND NOT EXISTS(SELECT 1 FROM prev_place p WHERE p.id=e.target)
                AND NOT EXISTS(SELECT 1 FROM held_section_target t WHERE t.id=e.target)
                AND NOT EXISTS(SELECT 1 FROM prev_section_target t WHERE t.id=e.target)
            UNION SELECT e.key FROM extension_target e JOIN missing m ON e.target=m.key
        ) DELETE FROM fact WHERE side=0 AND kind=18 AND key IN (SELECT key FROM missing))");
        tx.commit();
        check();
    } catch (...) {
        if (progress.failure) std::rethrow_exception(progress.failure);
        throw;
    }
}

namespace {

struct StoredHistoricalUnit {
    Carrier carrier = Carrier::Mlb;
    RowId maxSegment = 0;
    std::map<RowId, HistoricalSectionRow> rowsBySeq;
    std::map<RowId, Bytes> rawExtBySeq;
    std::set<std::string> definedIds;
    bool valid = true;
};

std::map<std::pair<std::string, std::string>, StoredHistoricalUnit> loadStoredHistoricalUnits(
    const Database &db, std::string_view tableName, const Check &check)
{
    std::map<std::pair<std::string, std::string>, StoredHistoricalUnit> units;
    struct RowKey {
        std::string playlist;
        Carrier carrier = Carrier::Mlb;
        RecordKind kind = Ext;
        Bytes body;
        bool operator==(const RowKey &) const = default;
    };
    std::map<std::pair<std::string, RowId>, RowKey> seen;
    const std::string sql = "SELECT segment,playlist,digest,carrier,record_kind,seq,body,raw FROM "
        + std::string(tableName) + " ORDER BY pos";
    Query rows(db, sql);
    while (rows.next()) {
        check();
        const auto seg = rows.integer(0);
        const auto playlist = std::string(rows.text(1));
        const auto dig = std::string(rows.text(2));
        const auto fmt = static_cast<Carrier>(rows.integer(3));
        const auto rk = static_cast<RecordKind>(rows.integer(4));
        const auto seq = rows.integer(5);
        const auto bodyView = rows.bytes(6);
        const auto rawView = rows.bytes(7);
        const Bytes bodyBytes(bodyView.begin(), bodyView.end());
        const Bytes rawBytes(rawView.begin(), rawView.end());
        const auto key = std::pair{dig, playlist};
        auto [it, inserted] = units.try_emplace(key, StoredHistoricalUnit{fmt, seg, {}, {}, {}, true});
        auto &unit = it->second;
        if (!inserted && unit.carrier != fmt) {
            unit.valid = false;
            continue;
        }
        unit.maxSegment = std::max(unit.maxSegment, seg);
        const RowKey rowKey{playlist, fmt, rk, bodyBytes};
        const auto [seenIt, seenInserted] = seen.try_emplace({dig, seq}, rowKey);
        if (!seenInserted && !(seenIt->second == rowKey)) {
            unit.valid = false;
            continue;
        }
        const auto [rowIt, rowInserted] = unit.rowsBySeq.try_emplace(seq, HistoricalSectionRow{rk, seq, bodyBytes});
        if (!rowInserted && (rowIt->second.kind != rk || rowIt->second.body != bodyBytes)) {
            unit.valid = false;
            continue;
        }
        unit.rawExtBySeq.try_emplace(seq, rawBytes);
        const bool isHdr = (rk == Header && fmt == Carrier::Mzt) || (rk == Section && fmt == Carrier::Mlb);
        if (!isHdr) {
            try {
                collectSectionRowIds(rk, decodeRecord(bodyBytes), unit.definedIds);
            } catch (const CodecError &) {
                unit.valid = false;
            }
        }
    }
    return units;
}

std::map<std::string, Value> loadHeldSectionHeaders(const Database &db, const Check &check)
{
    std::map<std::string, Value> headers;
    Query secs(db, "SELECT id,raw FROM section WHERE side=0 AND kind=19 ORDER BY id");
    while (secs.next()) {
        check();
        const auto wrapped = decodeRecord(secs.bytes(1));
        if (const auto *secBody = member(wrapped, "section"))
            headers.emplace(std::string(secs.text(0)), decodeRecord(encodeRecord(*secBody)));
    }
    return headers;
}

std::function<bool(std::string_view)> makeHeldTargetChecker(const Database &db,
    const std::map<std::string, Value> &heldHeaders)
{
    return [&db, &heldHeaders](std::string_view target) -> bool {
        const auto kind = prefix(target);
        if (kind == "track")
            return Query(db, "SELECT 1 FROM held_track WHERE id=?1 LIMIT 1", target).next();
        if (kind == "playlist")
            return heldHeaders.contains(std::string(target));
        if (kind == "ext") {
            return Query(db, "SELECT 1 FROM fact WHERE side=0 AND kind=18 AND key=?1 LIMIT 1", target).next();
        }
        std::optional<RecordKind> recKind;
        try {
            recKind = recordKind(kind);
        } catch (const CodecError &) {
            return false;
        }
        return Query(db, "SELECT 1 FROM fact WHERE side=0 AND kind=?1 AND key=?2 LIMIT 1",
            rank(*recKind), target).next();
    };
}

} // namespace

void CheckpointInventory::validatePassages(const std::function<bool()> &cancelled) const
{
    const Check check = [&] { cancel(cancelled); };
    check();
    Query missingNonSection(db, "SELECT detail FROM passage_missing_target ORDER BY detail LIMIT 1");
    if (missingNonSection.next())
        fail(CoreErrorCode::RecoveryRequired, std::string(missingNonSection.text(0)));
    // Refuse lossy publication if a retained portable extension passage targets
    // a section record absent from live sections, replayed ancestors, archives,
    // proposals, and preserved historical section contexts.
    std::set<std::string> uncovered;
    {
        Query missing(db, R"(SELECT p.id FROM passage_section_target p
            WHERE NOT EXISTS(SELECT 1 FROM held_place pl WHERE pl.id=p.id)
              AND NOT EXISTS(SELECT 1 FROM prev_place pl WHERE pl.id=p.id)
              AND NOT EXISTS(SELECT 1 FROM held_section_target st WHERE st.id=p.id)
              AND NOT EXISTS(SELECT 1 FROM prev_section_target st WHERE st.id=p.id)
              AND NOT EXISTS(SELECT 1 FROM archived_target at WHERE at.id=p.id)
              AND NOT EXISTS(SELECT 1 FROM proposal_target pt WHERE pt.id=p.id)
              AND NOT EXISTS(SELECT 1 FROM historical_target ht WHERE ht.id=p.id)
              AND NOT EXISTS(SELECT 1 FROM rollover_historical_target rt WHERE rt.id=p.id))");
        while (missing.next()) {
            check();
            uncovered.emplace(missing.text(0));
        }
    }
    if (!uncovered.empty()) {
        const auto heldHeaders = loadHeldSectionHeaders(db, check);
        const auto heldTargetCheck = makeHeldTargetChecker(db, heldHeaders);
        const auto units = loadStoredHistoricalUnits(db, "prev_historical_ext", check);
        for (const auto &[key, unit] : units) {
            check();
            if (uncovered.empty()) break;
            if (!unit.valid) continue;
            const auto hdrIt = heldHeaders.find(key.second);
            if (hdrIt == heldHeaders.end()) continue;
            bool covers = false;
            for (const auto &id : unit.definedIds) {
                if (uncovered.contains(id)) {
                    covers = true;
                    break;
                }
            }
            if (!covers) continue;
            std::vector<HistoricalSectionRow> ordered;
            ordered.reserve(unit.rowsBySeq.size());
            for (const auto &[seq, row] : unit.rowsBySeq) ordered.push_back(row);
            if (ordered.empty()
                || textMember(decodeRecord(ordered.front().body), "kind") != textMember(hdrIt->second, "kind"))
                continue;
            try {
                validateHistoricalSection(unit.carrier, key.second, ordered, check,
                    CoreErrorCode::RecoveryRequired, heldTargetCheck);
            } catch (const Failure &failure) {
                if (failure.error.code == CoreErrorCode::Cancelled) throw;
                continue;
            }
            for (const auto &id : unit.definedIds) uncovered.erase(id);
        }
    }
    if (!uncovered.empty()) {
        fail(CoreErrorCode::RecoveryRequired,
            "Cannot publish checkpoint losslessly. An extension targets a section record absent from the checkpoint");
    }
}

bool CheckpointInventory::prepareRolloverCandidate(const std::function<bool()> &cancelled)
{
    const Check check = [&] { cancel(cancelled); };
    check();
    Query missingNonSection(db, "SELECT detail FROM passage_missing_target ORDER BY detail LIMIT 1");
    if (missingNonSection.next())
        fail(CoreErrorCode::RecoveryRequired, std::string(missingNonSection.text(0)));

    Transaction tx(db);
    db.exec("DELETE FROM rollover_historical_ext; DELETE FROM rollover_historical_target;");

    std::set<std::string> uncovered;
    {
        Query missing(db, R"(SELECT p.id FROM passage_section_target p
            WHERE NOT EXISTS(SELECT 1 FROM held_place pl WHERE pl.id=p.id)
              AND NOT EXISTS(SELECT 1 FROM prev_place pl WHERE pl.id=p.id)
              AND NOT EXISTS(SELECT 1 FROM held_section_target st WHERE st.id=p.id)
              AND NOT EXISTS(SELECT 1 FROM prev_section_target st WHERE st.id=p.id)
              AND NOT EXISTS(SELECT 1 FROM archived_target at WHERE at.id=p.id)
              AND NOT EXISTS(SELECT 1 FROM proposal_target pt WHERE pt.id=p.id)
              AND NOT EXISTS(SELECT 1 FROM historical_target ht WHERE ht.id=p.id))");
        while (missing.next()) {
            check();
            uncovered.emplace(missing.text(0));
        }
    }
    if (uncovered.empty()) {
        tx.commit();
        return true;
    }

    const auto heldHeaders = loadHeldSectionHeaders(db, check);
    const auto heldTargetCheck = makeHeldTargetChecker(db, heldHeaders);

    // First account for validated historical section envelopes already present
    // in the candidate's retained ancestor prefix.
    {
        const auto prefixUnits = loadStoredHistoricalUnits(db, "prev_historical_ext", check);
        for (const auto &[key, unit] : prefixUnits) {
            check();
            if (uncovered.empty()) break;
            if (!unit.valid) continue;
            const auto hdrIt = heldHeaders.find(key.second);
            if (hdrIt == heldHeaders.end()) continue;
            bool covers = false;
            for (const auto &id : unit.definedIds) {
                if (uncovered.contains(id)) {
                    covers = true;
                    break;
                }
            }
            if (!covers) continue;
            std::vector<HistoricalSectionRow> ordered;
            ordered.reserve(unit.rowsBySeq.size());
            for (const auto &[seq, row] : unit.rowsBySeq) ordered.push_back(row);
            if (ordered.empty()
                || textMember(decodeRecord(ordered.front().body), "kind") != textMember(hdrIt->second, "kind"))
                continue;
            try {
                validateHistoricalSection(unit.carrier, key.second, ordered, check,
                    CoreErrorCode::RecoveryRequired, heldTargetCheck);
            } catch (const Failure &failure) {
                if (failure.error.code == CoreErrorCode::Cancelled) throw;
                continue;
            }
            for (const auto &id : unit.definedIds) uncovered.erase(id);
        }
    }

    // Materialize any still-uncovered historical section definitions from prior
    // recovery-historical-section/1 envelopes or verified active native ancestor
    // sections into the rolled-over tip so the published root is self-contained.
    if (!uncovered.empty()) {
        const auto savedUnits = loadStoredHistoricalUnits(db, "saved_historical_ext", check);
        using UnitKey = std::pair<std::string, std::string>;
        std::vector<UnitKey> orderedKeys;
        orderedKeys.reserve(savedUnits.size());
        for (const auto &[key, _] : savedUnits) orderedKeys.push_back(key);
        std::ranges::sort(orderedKeys, [&](const UnitKey &a, const UnitKey &b) {
            const auto &ua = savedUnits.at(a);
            const auto &ub = savedUnits.at(b);
            if (ua.maxSegment != ub.maxSegment) return ua.maxSegment > ub.maxSegment;
            return a < b;
        });
        for (const auto &key : orderedKeys) {
            check();
            if (uncovered.empty()) break;
            const auto &unit = savedUnits.at(key);
            if (!unit.valid) continue;
            const auto hdrIt = heldHeaders.find(key.second);
            if (hdrIt == heldHeaders.end()) continue;
            bool covers = false;
            for (const auto &id : unit.definedIds) {
                if (uncovered.contains(id)) {
                    covers = true;
                    break;
                }
            }
            if (!covers) continue;
            std::vector<HistoricalSectionRow> ordered;
            ordered.reserve(unit.rowsBySeq.size());
            for (const auto &[seq, row] : unit.rowsBySeq) ordered.push_back(row);
            if (ordered.empty()
                || textMember(decodeRecord(ordered.front().body), "kind") != textMember(hdrIt->second, "kind"))
                continue;
            try {
                validateHistoricalSection(unit.carrier, key.second, ordered, check,
                    CoreErrorCode::RecoveryRequired, heldTargetCheck);
            } catch (const Failure &failure) {
                if (failure.error.code == CoreErrorCode::Cancelled) throw;
                continue;
            }
            for (const auto &[seq, rawExt] : unit.rawExtBySeq) {
                (void)seq;
                write(db, "INSERT OR IGNORE INTO rollover_historical_ext VALUES(?1,?2)",
                    checkpointHistoricalSectionKind, ByteView(rawExt));
            }
            for (const auto &id : unit.definedIds) {
                write(db, "INSERT OR IGNORE INTO rollover_historical_target VALUES(?1)", id);
                uncovered.erase(id);
            }
        }
    }

    if (!uncovered.empty()) {
        std::map<std::string, std::pair<bool, bool>> heldRetiredState;
        {
            Query states(db, "SELECT playlist,retired,count FROM archive_state WHERE side=0");
            while (states.next()) {
                check();
                heldRetiredState.emplace(std::string(states.text(0)),
                    std::pair{states.integer(1) != 0, states.integer(2) > 0});
            }
        }
        Query ancSecs(db, R"(SELECT a.section_id,a.playlist,a.segment,a.header,d.digest
            FROM saved_ancestor_section a JOIN saved_segment_digest d USING(segment)
            WHERE a.retired=0 ORDER BY a.section_id DESC)");
        while (ancSecs.next() && !uncovered.empty()) {
            check();
            const auto ancPlaylist = std::string(ancSecs.text(1));
            const auto hdrIt = heldHeaders.find(ancPlaylist);
            if (hdrIt == heldHeaders.end()) continue;
            const auto ancHeaderRawView = ancSecs.bytes(3);
            const Bytes ancHeaderRaw(ancHeaderRawView.begin(), ancHeaderRawView.end());
            const auto ancHeader = decodeRecord(ancHeaderRaw);
            if (textMember(ancHeader, "kind") != textMember(hdrIt->second, "kind")) continue;
            if (const auto retIt = heldRetiredState.find(ancPlaylist);
                retIt != heldRetiredState.end() && retIt->second.first && !retIt->second.second
                && textMember(hdrIt->second, "revision") == textMember(ancHeader, "revision"))
                continue;
            std::vector<HistoricalSectionRow> ancRows;
            ancRows.push_back({Section, 0, ancHeaderRaw});
            std::set<std::string> ancIds;
            Query rows(db, R"(SELECT seq,kind,body FROM saved_ancestor_row
                WHERE section_id=?1 ORDER BY seq)", ancSecs.integer(0));
            while (rows.next()) {
                check();
                const auto rk = static_cast<RecordKind>(rows.integer(1));
                const auto raw = rows.bytes(2);
                const Bytes bodyBytes(raw.begin(), raw.end());
                collectSectionRowIds(rk, decodeRecord(bodyBytes), ancIds);
                ancRows.push_back({rk, rows.integer(0) + 1, bodyBytes});
            }
            bool covers = false;
            for (const auto &id : ancIds) {
                if (uncovered.contains(id)) {
                    covers = true;
                    break;
                }
            }
            if (!covers) continue;
            try {
                validateHistoricalSection(Carrier::Mlb, ancPlaylist, ancRows, check,
                    CoreErrorCode::RecoveryRequired, heldTargetCheck);
            } catch (const Failure &failure) {
                if (failure.error.code == CoreErrorCode::Cancelled) throw;
                continue;
            }
            const auto segDigestHex = std::string(ancSecs.text(4));
            const auto sectionDigestHex = historicalSectionDigest(segDigestHex, ancPlaylist, ancRows);
            for (const auto &row : ancRows) {
                auto payload = object();
                setMember(payload, "digest", stringValue(sectionDigestHex));
                setMember(payload, "carrier", stringValue("mlb"));
                setMember(payload, "record", stringValue(recordName(row.kind)));
                setMember(payload, "sequence", signedNumber(row.seq));
                setMember(payload, "body", decodeRecord(row.body));
                auto ext = object();
                setMember(ext, "kind", stringValue(checkpointHistoricalSectionKind));
                setMember(ext, "class", stringValue("private"));
                Value::Array about;
                about.push_back(stringValue(ancPlaylist));
                setMember(ext, "about", Value{std::move(about)});
                setMember(ext, "value", std::move(payload));
                const auto rawExt = encodeNamed(Ext, ext);
                write(db, "INSERT OR IGNORE INTO rollover_historical_ext VALUES(?1,?2)",
                    checkpointHistoricalSectionKind, ByteView(rawExt));
            }
            for (const auto &id : ancIds) {
                write(db, "INSERT OR IGNORE INTO rollover_historical_target VALUES(?1)", id);
                uncovered.erase(id);
            }
        }
    }

    if (!uncovered.empty()) {
        db.exec("DELETE FROM rollover_historical_ext; DELETE FROM rollover_historical_target;");
        tx.commit();
        return false;
    }
    tx.commit();
    return true;
}

void CheckpointInventory::placeListenWitnesses(const std::function<bool()> &cancelled)
{
    // Definitions in a verified ancestor remain available after a section
    // retires. An immutable listen published with just its legacy fallback
    // keeps that encoding when its lineage advances.
    Transaction tx(db);
    const bool hasPriorFallbacks = Query(db, R"(SELECT 1 FROM fact WHERE side=1 AND kind=18
        AND ext='org.muzaiten.recovery-listen-occurrence/1' LIMIT 1)").next();
    Query rows(db, R"(SELECT link.id,link.place,curb.raw,oldb.raw,p.id
        FROM listen_place link
        LEFT JOIN fact cur ON cur.side=0 AND cur.kind=?1 AND cur.key=link.id
        LEFT JOIN fact_blob curb ON curb.blob_id=cur.blob_id
        LEFT JOIN fact old ON old.side=1 AND old.kind=?1 AND old.key=link.id
        LEFT JOIN fact_blob oldb ON oldb.blob_id=old.blob_id
        LEFT JOIN (SELECT id FROM held_place UNION SELECT id FROM prev_place) p ON p.id=link.place
        ORDER BY link.id)", rank(Listen));
    while (rows.next()) {
        cancel(cancelled);
        const auto id = rows.text(0);
        const auto place = rows.text(1);
        if (rows.null(2))
            fail(CoreErrorCode::RecoveryRequired, "A recovery occurrence witness has no held listen");
        const bool restorablePlace = Query(db, R"(SELECT 1 FROM held_place WHERE id=?1
            UNION ALL SELECT 1 FROM archived_place WHERE id=?1 LIMIT 1)", place).next();
        if (!restorablePlace)
            fail(CoreErrorCode::RecoveryRequired,
                "Cannot publish checkpoint losslessly. A listen references an occurrence absent from the checkpoint");
        const bool existing = !rows.null(3);
        const bool defined = !rows.null(4);
        if (!existing && defined) continue;

        auto previous = existing ? decodeRecord(rows.bytes(3)) : object();
        auto *priorListen = editMember(previous, "listen");
        auto *priorPlace = priorListen ? editMember(*priorListen, "occurrence") : nullptr;
        const bool compatibleField = marked(priorPlace) || text(priorPlace) == place;
        const bool useStandardField = defined && (!existing || compatibleField);
        if (useStandardField && !hasPriorFallbacks) continue;

        auto fallback = occurrenceFallback(id, place);
        const bool hadFallback = existing && hasPriorFallbacks && Query(db, "SELECT 1 FROM fact WHERE side=1 AND kind=?1 AND key=?2",
            rank(Ext), "#" + hex(valueDigest(fallback))).next();
        const bool legacyOmission = !priorPlace && hadFallback;
        if (existing && !compatibleField && !legacyOmission)
            fail(CoreErrorCode::RecoveryRequired, "A protected listen has a different occurrence witness");

        if (hadFallback || !useStandardField)
            shared(Held, Ext, fallback, encodeNamed(Ext, fallback));
        if (useStandardField) continue;

        auto current = decodeRecord(rows.bytes(2));
        auto &listen = *editMember(current, "listen");
        auto *curPlace = editMember(listen, "occurrence");
        if (marked(priorPlace)) setMember(listen, "occurrence", std::move(*priorPlace));
        else if (!marked(curPlace)) eraseMember(listen, "occurrence");
        const auto raw = encodeNamed(Listen, listen);
        replaceFact(Held, Listen, id, raw);
    }
    {
        std::map<std::string, std::string> emittedWitnesses;
        Query emitted(db, R"(SELECT b.raw FROM fact f JOIN fact_blob b ON b.blob_id=f.blob_id
            WHERE f.side=0 AND f.kind=18
            AND f.ext='org.muzaiten.recovery-listen-occurrence/1')");
        while (emitted.next()) {
            cancel(cancelled);
            const auto wrapped = decodeRecord(emitted.bytes(0));
            const auto *extBody = member(wrapped, "ext");
            if (!extBody)
                fail(CoreErrorCode::RecoveryRequired, "Invalid recovery occurrence witness");
            const auto [listenId, occId] = validateListenOccurrenceWitness(*extBody, CoreErrorCode::RecoveryRequired);
            Query listenRow(db, R"(SELECT b.raw FROM fact f JOIN fact_blob b ON b.blob_id=f.blob_id
                WHERE f.side=0 AND f.kind=?1 AND f.key=?2)",
                rank(Listen), listenId);
            if (!listenRow.next())
                fail(CoreErrorCode::RecoveryRequired, "A recovery occurrence witness has no held listen");
            const auto listenWrapped = decodeRecord(listenRow.bytes(0));
            const auto *listenBody = member(listenWrapped, "listen");
            if (!listenBody)
                fail(CoreErrorCode::RecoveryRequired, "A recovery occurrence witness has no held listen");
            const auto *standard = member(*listenBody, "occurrence");
            if (standard && !marked(standard) && asText(*standard) != occId)
                fail(CoreErrorCode::RecoveryRequired, "Recovery occurrence disagrees with the standard listen");
            const bool restorablePlace = Query(db, R"(SELECT 1 FROM held_place WHERE id=?1
                UNION ALL SELECT 1 FROM archived_place WHERE id=?1 LIMIT 1)", occId).next();
            if (!restorablePlace)
                fail(CoreErrorCode::RecoveryRequired, "Recovery occurrence has no held place");
            const auto [seenIt, seenInserted] = emittedWitnesses.try_emplace(listenId, occId);
            if (!seenInserted && seenIt->second != occId)
                fail(CoreErrorCode::RecoveryRequired, "A listen has contradictory occurrence witnesses");
        }
    }
    tx.commit();
}

namespace {

// Selects the facts of a copy that its last point does not hold in the same form.
std::string changedFact(bool everyBody)
{
    return std::string(everyBody ? "" : "cur.blob_id<>0 AND ") + R"(NOT EXISTS (SELECT 1 FROM fact old
        WHERE old.side=1 AND old.kind=cur.kind AND old.key=cur.key AND old.digest=cur.digest))";
}

} // namespace

bool CheckpointInventory::compareAdvance(const std::function<bool()> &cancelled)
{
    // Missing rows must never be silently interpreted as deletion. Whole
    // sections represent retirement explicitly, including evicted queues.
    if (Query(db, R"(SELECT 1 FROM fact old WHERE old.side=1
        AND old.ext<>'org.muzaiten.recovery-retired-section-row/1'
        AND old.ext<>'org.muzaiten.recovery-section-archive/1'
        AND old.ext<>'org.muzaiten.recovery-historical-section/1' AND NOT EXISTS
        (SELECT 1 FROM fact cur WHERE cur.side=0 AND cur.kind=old.kind AND cur.key=old.key) LIMIT 1)").next() ||
        Query(db, R"(SELECT 1 FROM section old WHERE old.side=1 AND old.kind=19 AND NOT EXISTS
        (SELECT 1 FROM section cur WHERE cur.side=0 AND cur.id=old.id AND cur.kind=19) LIMIT 1)").next())
        fail(CoreErrorCode::RecoveryRequired, "The store has lost previously protected holdings");

    // Section coordinates differ between the snapshot and the wire observer.
    // Compare each stream in its original order, using the canonical records.
    Query sections(db, "SELECT id,raw FROM section WHERE side=0 AND kind=19 ORDER BY id");
    while (sections.next()) {
        cancel(cancelled);
        const auto id = std::string(sections.text(0));
        if (const auto prevKindIt = previousSectionKinds.find(id); prevKindIt != previousSectionKinds.end()) {
            const auto wrapped = decodeRecord(sections.bytes(1));
            const auto *secBody = member(wrapped, "section");
            if (!secBody || textMember(*secBody, "kind") != prevKindIt->second)
                fail(CoreErrorCode::RecoveryRequired, "Checkpoint chain changes playlist document kind");
        }
        constexpr auto sql = "SELECT raw FROM section WHERE side=?1 AND id=?2 ORDER BY kind,seq,pos";
        Query current(db, sql, Held, id), previous(db, sql, Previous, id);
        bool differs = false;
        while (current.next()) {
            cancel(cancelled);
            if (!previous.next() || !std::ranges::equal(current.bytes(0), previous.bytes(0))) {
                differs = true;
                break;
            }
        }
        if (differs || previous.next()) write(db, "INSERT INTO changed VALUES(?1)", id);
    }

    bool archiveChanged = false;
    {
        Query curArchives(db, "SELECT playlist,retired,count,snapshot FROM archive_state WHERE side=0 ORDER BY playlist");
        while (curArchives.next()) {
            cancel(cancelled);
            const auto playlist = curArchives.text(0);
            const auto retired = curArchives.integer(1);
            const auto count = curArchives.integer(2);
            const auto snapshot = curArchives.text(3);
            Query prevArchive(db, "SELECT retired,count,snapshot FROM archive_state WHERE side=1 AND playlist=?1", playlist);
            if (prevArchive.next()) {
                if (prevArchive.integer(0) != retired || prevArchive.integer(1) != count || prevArchive.text(2) != snapshot) {
                    archiveChanged = true;
                    break;
                }
            } else if (retired != 0 || count > 0) {
                const bool rowsDiffer = Query(db, R"(
                    SELECT 1 FROM archive_row cur WHERE cur.side=0 AND cur.playlist=?1 AND cur.snapshot=?2
                      AND NOT EXISTS(SELECT 1 FROM archive_row old WHERE old.side=1 AND old.playlist=?1
                          AND old.snapshot='' AND old.record_kind=cur.record_kind AND old.seq=cur.seq AND old.body=cur.body)
                    UNION ALL
                    SELECT 1 FROM archive_row old WHERE old.side=1 AND old.playlist=?1 AND old.snapshot=''
                      AND NOT EXISTS(SELECT 1 FROM archive_row cur WHERE cur.side=0 AND cur.playlist=?1
                          AND cur.snapshot=?2 AND cur.record_kind=old.record_kind AND cur.seq=old.seq AND cur.body=old.body)
                    LIMIT 1)", playlist, snapshot).next();
                if (rowsDiffer) {
                    archiveChanged = true;
                    break;
                }
            }
        }
    }

    return archiveChanged || Query(db, "SELECT 1 FROM changed LIMIT 1").next()
        || Query(db, "SELECT 1 FROM fact cur WHERE cur.side=0 AND " + changedFact(everyBody) + " LIMIT 1").next();
}

Value checkpointFrontier(const CheckpointManifest &manifest)
{
    auto watermark = [&](std::string_view store, std::string_view mark) {
        auto entry = object();
        setMember(entry, "store", stringValue(store));
        setMember(entry, "watermark", stringValue(mark));
        return entry;
    };
    Value::Array result;
    result.push_back(watermark("core", std::to_string(manifest.cut.coreFrontier)));
    result.push_back(watermark("history", std::to_string(manifest.cut.historyFrontier)));
    result.push_back(watermark("pair", std::to_string(manifest.cut.applied)));
    result.push_back(watermark("installation", manifest.lineage.installation));
    result.push_back(watermark("core-origin", manifest.lineage.coreOrigin));
    result.push_back(watermark("history-origin", manifest.lineage.historyOrigin));
    return {std::move(result)};
}

Digest CheckpointInventory::writeDocument(std::ostream &output, Side side, const CheckpointManifest &manifest,
    const BundleRecoveryPoint *base, CheckpointMetrics &metrics, const std::function<bool()> &cancelled)
{
    // All shared ordering is by primary key or the partial extension index.
    // Section rows use their own current/former and revision coordinates.
    // A changed record without a body is an error, never a gap in the document.
    const RowId delta = base != nullptr;
    const std::string wanted = delta ? " AND " + changedFact(everyBody) : std::string();
    const auto sharedRows = R"(SELECT cur.kind,b.raw FROM fact cur
        LEFT JOIN fact_blob b ON b.blob_id=cur.blob_id
        WHERE cur.side=?1 AND cur.kind<18)" + wanted + " ORDER BY cur.kind,cur.key";
    const auto extensions = R"(SELECT kind,raw FROM (
        SELECT cur.kind AS kind,cur.ext AS ext,b.raw AS raw FROM fact cur
            LEFT JOIN fact_blob b ON b.blob_id=cur.blob_id
            WHERE cur.side=?1 AND cur.kind=18)" + wanted + R"(
        UNION ALL
        SELECT 18 AS kind,ext,raw FROM emit_archive_ext
    ) ORDER BY ext,raw)";
    const std::string sectionRows = std::string("SELECT kind,raw FROM section cur WHERE side=?1")
        + (delta ? " AND EXISTS (SELECT 1 FROM changed WHERE id=cur.id)" : "") + " ORDER BY id,kind,seq,pos";
    const auto &generation = manifest.segments.back().generation;
    const auto inventory = [&](std::string_view group, std::string_view id) {
        QueryResetGuard guard{*stmtInsertInventory};
        stmtInsertInventory->bindText(1, group);
        stmtInsertInventory->bindText(2, id);
        if (stmtInsertInventory->next()) fail(CoreErrorCode::Storage, "Unexpected result from domain store write");
    };
    db.exec("DELETE FROM inventory; DELETE FROM emit_archive_ext;");
    {
        Transaction tx(db);
        emitQueueHints(side, delta, [&] { cancel(cancelled); });
        const auto emitSnapshotRows = [&](Side rowSide, std::string_view playlist, std::string_view snapshot, bool deduplicate) {
            Query snapRows(db, R"(SELECT cur.raw FROM archive_row cur
                WHERE cur.side=?1 AND cur.playlist=?2 AND cur.snapshot=?3
                  AND (NOT ?4 OR NOT EXISTS(
                      SELECT 1 FROM archive_row old WHERE old.side=1 AND old.playlist=cur.playlist
                          AND old.snapshot=cur.snapshot AND old.record_kind=cur.record_kind
                          AND old.seq=cur.seq AND old.body=cur.body))
                ORDER BY cur.record_kind,cur.seq,cur.body)",
                rowSide, playlist, snapshot, RowId(deduplicate ? 1 : 0));
            while (snapRows.next()) {
                cancel(cancelled);
                write(db, "INSERT OR IGNORE INTO emit_archive_ext VALUES(?1,?2)",
                    checkpointArchiveRowKind, snapRows.bytes(0));
            }
        };
        if (side == Held) {
            db.exec(R"(INSERT OR IGNORE INTO emit_archive_ext
                SELECT r.ext,r.raw FROM rollover_historical_ext r
                WHERE NOT EXISTS(SELECT 1 FROM fact cur JOIN fact_blob b ON b.blob_id=cur.blob_id
                    WHERE cur.side=0 AND cur.kind=18 AND b.raw=r.raw))");
            Query states(db, "SELECT playlist,retired,count,snapshot FROM archive_state WHERE side=0 ORDER BY playlist");
            while (states.next()) {
                cancel(cancelled);
                const auto playlist = states.text(0);
                const bool retired = states.integer(1) != 0;
                const auto count = static_cast<std::uint64_t>(states.integer(2));
                const auto snapshot = states.text(3);
                if (!delta) {
                    if (retired || count > 0) {
                        const auto manifestRaw = encodeArchiveManifest(playlist, retired, count, snapshot, generation);
                        write(db, "INSERT OR IGNORE INTO emit_archive_ext VALUES(?1,?2)",
                            checkpointArchiveManifestKind, ByteView(manifestRaw));
                        emitSnapshotRows(Held, playlist, snapshot, false);
                    }
                    continue;
                }
                Query prev(db, "SELECT retired,count,snapshot FROM archive_state WHERE side=1 AND playlist=?1", playlist);
                if (prev.next()) {
                    if ((prev.integer(0) != 0) == retired && static_cast<std::uint64_t>(prev.integer(1)) == count
                        && prev.text(2) == snapshot)
                        continue;
                    const auto manifestRaw = encodeArchiveManifest(playlist, retired, count, snapshot, generation);
                    write(db, "INSERT OR IGNORE INTO emit_archive_ext VALUES(?1,?2)",
                        checkpointArchiveManifestKind, ByteView(manifestRaw));
                    emitSnapshotRows(Held, playlist, snapshot, true);
                } else {
                    const bool prevHadLegacy = Query(db, R"(SELECT 1 FROM archive_row
                        WHERE side=1 AND playlist=?1 AND snapshot='' LIMIT 1)", playlist).next();
                    if (retired || count > 0 || prevHadLegacy) {
                        const auto manifestRaw = encodeArchiveManifest(playlist, retired, count, snapshot, generation);
                        write(db, "INSERT OR IGNORE INTO emit_archive_ext VALUES(?1,?2)",
                            checkpointArchiveManifestKind, ByteView(manifestRaw));
                        emitSnapshotRows(Held, playlist, snapshot, false);
                    }
                }
            }
        } else {
            const auto checkCancel = [&] { cancel(cancelled); };
            const auto parseCarrier = [](std::string_view name) {
                if (name == "mzt") return Carrier::Mzt;
                if (name == "mhm") return Carrier::Mhm;
                if (name == "mlb") return Carrier::Mlb;
                fail(CoreErrorCode::RecoveryRequired, "Unknown recovery carrier in checkpoint");
            };
            const auto collectRecIds = [](RecordKind kind, const Value &body, std::set<std::string> &out) {
                if (kind == Occurrence || kind == Former || kind == Version
                    || kind == Revision || kind == Proposal) {
                    if (const auto recId = textMember(body, "id"); !recId.empty())
                        out.emplace(recId);
                } else if (kind == Trace) {
                    for (const auto &episode : items(member(body, "episodes"))) {
                        if (const auto epId = textMember(episode, "id"); !epId.empty())
                            out.emplace(epId);
                    }
                }
            };

            std::map<std::string, bool> prevSectionRetired;
            std::map<std::string, Value> prevSectionHeaders;
            std::set<std::string> prevManifestPlaylists;
            {
                Query secs(db, "SELECT id,raw FROM section WHERE side=1 AND kind=19 ORDER BY id");
                while (secs.next()) {
                    checkCancel();
                    const auto playlist = std::string(secs.text(0));
                    const auto wrapped = decodeRecord(secs.bytes(1));
                    const auto *secBody = member(wrapped, "section");
                    if (!secBody) fail(CoreErrorCode::RecoveryRequired, "Invalid checkpoint section header");
                    auto hdr = decodeRecord(encodeRecord(*secBody));
                    const auto *retFlag = get<bool>(member(hdr, "retired"));
                    prevSectionRetired.emplace(playlist, retFlag && *retFlag);
                    prevSectionHeaders.emplace(playlist, std::move(hdr));
                }
                Query manifests(db, "SELECT playlist FROM archive_state WHERE side=1");
                while (manifests.next()) {
                    checkCancel();
                    const auto playlist = std::string(manifests.text(0));
                    if (!prevSectionRetired.contains(playlist))
                        fail(CoreErrorCode::RecoveryRequired, "Archived section has no held playlist");
                    prevManifestPlaylists.insert(playlist);
                }
            }

            std::map<std::string, Bytes> prevWireExtById;
            std::map<std::string, Bytes> prevPassageExtById;
            std::map<std::string, std::vector<Bytes>> prevInertExtById;
            std::map<std::string, std::pair<Carrier, Bytes>> prevPassageScopes;
            std::map<std::pair<std::string, RowId>, Bytes> prevPassageRecords;
            struct PrevInertRowKey {
                std::string playlist;
                Carrier carrier = Carrier::Mlb;
                RecordKind kind = Ext;
                Bytes body;
                bool operator==(const PrevInertRowKey &) const = default;
            };
            std::map<std::pair<std::string, RowId>, PrevInertRowKey> prevInertRows;
            std::set<std::string> prevReferencedTargets;
            struct PrevProposalRow {
                RecordKind kind;
                RowId seq = 0;
                Bytes rawBody;
            };
            struct PrevProposalUnit {
                bool hasHeader = false;
                Carrier carrier = Carrier::Mlb;
                bool retired = false;
                Bytes headerBytes;
                std::optional<std::string> segment;
                Value header;
                std::map<RowId, PrevProposalRow> rowsBySeq;
            };
            std::map<std::pair<std::string, std::string>, PrevProposalUnit> prevProposals;
            struct PrevHistUnit {
                Carrier carrier = Carrier::Mlb;
                std::map<RowId, HistoricalSectionRow> rowsBySeq;
                std::set<std::string> definedIds;
            };
            std::map<std::pair<std::string, std::string>, PrevHistUnit> prevHistorical;
            std::vector<std::pair<Carrier, Value>> prevPassages;
            std::vector<std::pair<std::string, std::string>> prevListenWitnesses;

            {
                Query listens(db, "SELECT b.raw FROM fact f JOIN fact_blob b ON b.blob_id=f.blob_id WHERE f.side=1 AND f.kind=?1", rank(Listen));
                while (listens.next()) {
                    checkCancel();
                    const auto wrapped = decodeRecord(listens.bytes(0));
                    if (const auto *body = member(wrapped, "listen")) {
                        if (const auto occ = textMember(*body, "occurrence"); !occ.empty())
                            prevReferencedTargets.emplace(occ);
                    }
                }
                Query exts(db, "SELECT f.ext,b.raw FROM fact f JOIN fact_blob b ON b.blob_id=f.blob_id WHERE f.side=1 AND f.kind=18");
                while (exts.next()) {
                    checkCancel();
                    const auto extKind = std::string(exts.text(0));
                    const auto wrapped = decodeRecord(exts.bytes(1));
                    const auto *body = member(wrapped, "ext");
                    if (!body) continue;
                    if (extKind == "org.muzaiten.recovery-listen-occurrence/1") {
                        auto [listenId, occId] = validateListenOccurrenceWitness(*body, CoreErrorCode::RecoveryRequired);
                        prevReferencedTargets.insert(occId);
                        prevListenWitnesses.emplace_back(std::move(listenId), std::move(occId));
                        continue;
                    }
                    if (extKind == "org.muzaiten.recovery-portable-passage/1") {
                        const auto &about = items(member(*body, "about"));
                        const auto *payload = member(*body, "value");
                        const auto *scopeVal = payload ? member(*payload, "scope") : nullptr;
                        const auto *extBody = payload ? member(*payload, "body") : nullptr;
                        if (about.size() != 1 || asText(about[0]) != manifest.lineage.coreOrigin)
                            fail(CoreErrorCode::RecoveryRequired, "Recovery passage has another checkpoint origin");
                        if (!payload || !get<Value::Map>(payload) || !scopeVal || !extBody)
                            fail(CoreErrorCode::RecoveryRequired, "Invalid recovery passage in checkpoint");
                        const auto dig = std::string(textMember(*payload, "digest"));
                        if (!validLowerHexDigest(dig))
                            fail(CoreErrorCode::RecoveryRequired, "Invalid recovery source digest");
                        const auto seq = integerField(*payload, "sequence");
                        const auto format = parseCarrier(textMember(*payload, "carrier"));
                        validateRecoveryPassageFields(format, seq, *scopeVal, *extBody,
                            CoreErrorCode::RecoveryRequired);
                        const auto scopeBytes = encodeRecord(*scopeVal);
                        const auto [scopeIt, scopeInserted] = prevPassageScopes.try_emplace(
                            dig, std::pair{format, scopeBytes});
                        if (!scopeInserted && (scopeIt->second.first != format || scopeIt->second.second != scopeBytes))
                            fail(CoreErrorCode::RecoveryRequired, "Recovery passage disagrees about its source scope");
                        const auto extRaw = encodeRecord(*extBody);
                        const auto [recIt, recInserted] = prevPassageRecords.try_emplace({dig, seq}, extRaw);
                        if (!recInserted && recIt->second != extRaw)
                            fail(CoreErrorCode::RecoveryRequired, "Recovery passage disagrees about its source record");
                        for (const auto &target : items(member(*extBody, "about"))) {
                            const auto targetId = asText(target);
                            if (oneOf(prefix(targetId), "occurrence|version|revision|proposal|episode"))
                                prevReferencedTargets.emplace(targetId);
                        }
                        if (const auto extId = textMember(*extBody, "id"); !extId.empty()) {
                            const auto key = std::string(extId);
                            auto [passIt, passInserted] = prevPassageExtById.try_emplace(key, extRaw);
                            if (!passInserted && passIt->second != extRaw) {
                                try {
                                    auto earlier = decodeRecord(passIt->second);
                                    auto incoming = decodeRecord(extRaw);
                                    joinImmutableRecord(Ext, earlier, incoming);
                                    passIt->second = encodeRecord(earlier);
                                } catch (const CodecError &error) {
                                    fail(CoreErrorCode::RecoveryRequired,
                                        std::string("Contradictory recovery passage extension: ") + error.what());
                                }
                            }
                        }
                        prevPassages.emplace_back(format, decodeRecord(extRaw));
                        continue;
                    }
                    if (extKind == checkpointInertExtensionKind) {
                        const auto &about = items(member(*body, "about"));
                        if (about.size() != 1 || asText(about[0]) != manifest.lineage.coreOrigin)
                            fail(CoreErrorCode::RecoveryRequired, "Recovery inert extension has another checkpoint origin");
                        if (textMember(*body, "class") != "private")
                            fail(CoreErrorCode::RecoveryRequired, "Invalid recovery inert extension class");
                        const auto *payload = member(*body, "value");
                        const auto *extBody = payload ? member(*payload, "body") : nullptr;
                        if (!payload || !extBody)
                            fail(CoreErrorCode::RecoveryRequired, "Invalid recovery inert extension in checkpoint");
                        const auto dig = std::string(textMember(*payload, "digest"));
                        const auto seq = integerField(*payload, "sequence");
                        if (!validLowerHexDigest(dig) || seq < 0)
                            fail(CoreErrorCode::RecoveryRequired, "Invalid recovery inert extension in checkpoint");
                        const auto format = parseCarrier(textMember(*payload, "carrier"));
                        try {
                            checkRecordShape(Ext, *extBody, format, ValueProfile::Muzaiten);
                            checkSemanticRecord(Ext, *extBody);
                        } catch (const CodecError &error) {
                            fail(CoreErrorCode::RecoveryRequired, std::string("Invalid recovery inert extension: ") + error.what());
                        }
                        const auto extId = std::string(textMember(*extBody, "id"));
                        if (extId.empty() || prefix(extId) != "ext" || !isPortableConfigurationExt(*extBody))
                            fail(CoreErrorCode::RecoveryRequired, "Invalid recovery inert extension in checkpoint");
                        const auto extRaw = encodeRecord(*extBody);
                        const PrevInertRowKey rowKey{{}, format, Ext, extRaw};
                        const auto [rowIt, rowInserted] = prevInertRows.try_emplace({dig, seq}, rowKey);
                        if (!rowInserted && !(rowIt->second == rowKey))
                            fail(CoreErrorCode::RecoveryRequired, "Contradictory recovery inert extension");
                        if (rowInserted) prevInertExtById[extId].push_back(extRaw);
                        continue;
                    }
                    if (extKind == "org.muzaiten.recovery-portable-order-proposal/1") {
                        const auto &about = items(member(*body, "about"));
                        const auto *payload = member(*body, "value");
                        if (about.size() != 1 || !payload || !get<Value::Map>(payload))
                            fail(CoreErrorCode::RecoveryRequired, "Invalid recovery proposal in checkpoint");
                        const auto playlist = std::string(asText(about[0]));
                        checkCheckpointIdentity(playlist, "playlist", CoreErrorCode::RecoveryRequired);
                        const auto dig = std::string(textMember(*payload, "digest"));
                        const auto seq = integerField(*payload, "sequence");
                        const auto recName = textMember(*payload, "record");
                        const auto *recBody = member(*payload, "body");
                        if (!validLowerHexDigest(dig) || !recBody || !get<Value::Map>(recBody))
                            fail(CoreErrorCode::RecoveryRequired, "Invalid recovery proposal in checkpoint");
                        auto &unit = prevProposals[{playlist, dig}];
                        if (seq == -1) {
                            const auto *retFlag = get<bool>(member(*payload, "retired"));
                            const auto format = parseCarrier(textMember(*payload, "carrier"));
                            if (recName != "header" || !retFlag || format == Carrier::Mhm)
                                fail(CoreErrorCode::RecoveryRequired, "Invalid recovery proposal header in checkpoint");
                            std::optional<std::string> segOpt;
                            if (const auto *segVal = member(*payload, "segment")) {
                                const auto segText = asText(*segVal);
                                if (!validLowerHexDigest(segText))
                                    fail(CoreErrorCode::RecoveryRequired, "Invalid recovery proposal segment digest");
                                segOpt = std::string(segText);
                            }
                            const auto rawHeader = encodeRecord(*recBody);
                            if (unit.hasHeader) {
                                if (unit.carrier != format || unit.retired != *retFlag
                                    || unit.headerBytes != rawHeader)
                                    fail(CoreErrorCode::RecoveryRequired, "Contradictory recovery proposal header");
                                if (unit.segment != segOpt)
                                    fail(CoreErrorCode::RecoveryRequired, "Contradictory recovery proposal segment");
                            } else {
                                unit.hasHeader = true;
                                unit.carrier = format;
                                unit.retired = *retFlag;
                                unit.headerBytes = rawHeader;
                                unit.segment = std::move(segOpt);
                                unit.header = decodeRecord(rawHeader);
                            }
                        } else if (seq >= 0) {
                            RecordKind recKind = Ext;
                            try {
                                recKind = recordKind(recName);
                            } catch (const CodecError &) {
                                fail(CoreErrorCode::RecoveryRequired, "Invalid recovery proposal row");
                            }
                            if (recKind <= Section || recKind >= Trailer)
                                fail(CoreErrorCode::RecoveryRequired, "Invalid recovery proposal row");
                            const auto rawRow = encodeRecord(*recBody);
                            const auto [rowIt, rowInserted] = unit.rowsBySeq.try_emplace(
                                seq, PrevProposalRow{recKind, seq, rawRow});
                            if (!rowInserted && (rowIt->second.kind != recKind || rowIt->second.rawBody != rawRow))
                                fail(CoreErrorCode::RecoveryRequired, "Contradictory recovery proposal row");
                        } else {
                            fail(CoreErrorCode::RecoveryRequired, "Invalid recovery proposal row");
                        }
                        continue;
                    }
                    if (extKind == checkpointHistoricalSectionKind) {
                        const auto &about = items(member(*body, "about"));
                        const auto *payload = member(*body, "value");
                        if (about.size() != 1 || !payload)
                            fail(CoreErrorCode::RecoveryRequired, "Invalid recovery historical section in checkpoint");
                        if (textMember(*body, "class") != "private")
                            fail(CoreErrorCode::RecoveryRequired, "Invalid recovery historical section class");
                        const auto playlist = std::string(asText(about[0]));
                        const auto dig = std::string(textMember(*payload, "digest"));
                        const auto format = parseCarrier(textMember(*payload, "carrier"));
                        const auto recKind = recordKind(textMember(*payload, "record"));
                        const auto seq = integerField(*payload, "sequence");
                        const auto *recBody = member(*payload, "body");
                        if (!validLowerHexDigest(dig) || seq < 0 || !recBody || format == Carrier::Mhm)
                            fail(CoreErrorCode::RecoveryRequired, "Invalid recovery historical section in checkpoint");
                        const auto rawRow = encodeRecord(*recBody);
                        const PrevInertRowKey rowKey{playlist, format, recKind, rawRow};
                        const auto [inertIt, inertInserted] = prevInertRows.try_emplace({dig, seq}, rowKey);
                        if (!inertInserted && !(inertIt->second == rowKey))
                            fail(CoreErrorCode::RecoveryRequired, "Contradictory recovery historical section row");
                        auto [it, inserted] = prevHistorical.try_emplace({dig, playlist}, PrevHistUnit{format, {}, {}});
                        if (!inserted && it->second.carrier != format)
                            fail(CoreErrorCode::RecoveryRequired, "Recovery historical section mixes carrier formats");
                        const auto [rowIt, rowInserted] = it->second.rowsBySeq.try_emplace(
                            seq, HistoricalSectionRow{recKind, seq, rawRow});
                        if (!rowInserted && (rowIt->second.kind != recKind || rowIt->second.body != rawRow))
                            fail(CoreErrorCode::RecoveryRequired, "Contradictory recovery historical section row");
                        const bool isHdr = (recKind == Header && format == Carrier::Mzt)
                            || (recKind == Section && format == Carrier::Mlb);
                        if (!isHdr) collectRecIds(recKind, *recBody, it->second.definedIds);
                        continue;
                    }
                    if (extKind.starts_with("org.muzaiten.recovery-") || extKind == "org.muzaiten.delivery-obligation/1")
                        continue;
                    if (const auto extId = textMember(*body, "id"); !extId.empty())
                        prevWireExtById.emplace(std::string(extId), encodeRecord(*body));
                    for (const auto &target : items(member(*body, "about"))) {
                        const auto targetId = asText(target);
                        if (oneOf(prefix(targetId), "occurrence|version|revision|proposal|episode"))
                            prevReferencedTargets.emplace(targetId);
                    }
                }
            }

            const auto prevHoldsTarget = [&](std::string_view target) -> bool {
                const auto kind = prefix(target);
                if (kind == "track")
                    return Query(db, "SELECT 1 FROM prev_track WHERE id=?1 LIMIT 1", target).next();
                if (kind == "playlist")
                    return prevSectionRetired.contains(std::string(target));
                if (kind == "ext") {
                    const auto key = std::string(target);
                    return prevWireExtById.contains(key) || prevPassageExtById.contains(key)
                        || prevInertExtById.contains(key);
                }
                std::optional<RecordKind> recKind;
                try {
                    recKind = recordKind(kind);
                } catch (const CodecError &) {
                    return false;
                }
                return Query(db, "SELECT 1 FROM fact WHERE side=1 AND kind=?1 AND key=?2 LIMIT 1",
                    rank(*recKind), target).next();
            };

            std::set<std::string> prevProposalCoveredTargets;
            for (const auto &[key, unit] : prevProposals) {
                checkCancel();
                const auto &[playlist, dig] = key;
                (void)dig;
                if (!prevSectionHeaders.contains(playlist) || !unit.hasHeader)
                    fail(CoreErrorCode::RecoveryRequired, "Recovery proposal has no held playlist or header");
                std::vector<HistoricalSectionRow> ordered;
                ordered.reserve(unit.rowsBySeq.size());
                std::set<std::string> ids;
                for (const auto &[seq, row] : unit.rowsBySeq) {
                    ordered.push_back({row.kind, seq, row.rawBody});
                    collectRecIds(row.kind, decodeRecord(row.rawBody), ids);
                }
                validatePortableProposal(unit.carrier, playlist, textMember(prevSectionHeaders.at(playlist), "kind"),
                    unit.header, unit.retired, ordered, checkCancel, CoreErrorCode::RecoveryRequired, prevHoldsTarget);
                prevProposalCoveredTargets.merge(ids);
            }

            for (const auto &[key, hist] : prevHistorical) {
                checkCancel();
                if (!prevSectionHeaders.contains(key.second))
                    fail(CoreErrorCode::RecoveryRequired, "Recovery historical section needs a held playlist");
                std::vector<HistoricalSectionRow> ordered;
                ordered.reserve(hist.rowsBySeq.size());
                for (const auto &[seq, row] : hist.rowsBySeq) ordered.push_back(row);
                if (ordered.empty()
                    || textMember(decodeRecord(ordered.front().body), "kind") != textMember(prevSectionHeaders.at(key.second), "kind"))
                    fail(CoreErrorCode::RecoveryRequired, "Recovery historical section header disagrees with playlist kind");
                validateHistoricalSection(hist.carrier, key.second, ordered, checkCancel,
                    CoreErrorCode::RecoveryRequired, prevHoldsTarget);
            }

            struct PrevSectionState {
                RowId segment = 0;
                bool retired = false;
            };
            std::map<std::string, std::vector<PrevSectionState>> prevSectionStates;
            {
                Query states(db, "SELECT playlist,segment,retired FROM prev_section_state ORDER BY playlist,pos");
                while (states.next()) {
                    checkCancel();
                    prevSectionStates[std::string(states.text(0))].push_back({
                        states.integer(1), states.integer(2) != 0});
                }
            }
            std::map<std::string, std::set<std::string>> prevStandardActiveOccs;
            std::set<std::string> prevWireSectionIds;
            std::set<std::string> prevCoveredTargets = prevProposalCoveredTargets;
            {
                Query secRows(db, "SELECT id,kind,raw FROM section WHERE side=1 AND kind<>19");
                while (secRows.next()) {
                    checkCancel();
                    const auto playlist = std::string(secRows.text(0));
                    const auto recKind = static_cast<RecordKind>(secRows.integer(1));
                    const auto wrapped = decodeRecord(secRows.bytes(2));
                    const auto *recBody = member(wrapped, recordName(recKind));
                    if (!recBody) continue;
                    collectRecIds(recKind, *recBody, prevCoveredTargets);
                    collectRecIds(recKind, *recBody, prevWireSectionIds);
                    if ((recKind == Occurrence || recKind == Former) && !prevSectionRetired.at(playlist)) {
                        if (const auto occId = textMember(*recBody, "id"); !occId.empty())
                            prevStandardActiveOccs[playlist].emplace(occId);
                    }
                }
            }
            {
                std::vector<std::pair<RowId, std::string>> staleAssertions;
                Query assertions(db, "SELECT f.kind,f.key,b.raw FROM fact f JOIN fact_blob b ON b.blob_id=f.blob_id WHERE f.side=1 AND f.kind IN (?1,?2)",
                    rank(Evidence), rank(Annotation));
                while (assertions.next()) {
                    checkCancel();
                    const auto recKind = static_cast<RecordKind>(assertions.integer(0));
                    const auto wrapped = decodeRecord(assertions.bytes(2));
                    const auto *recBody = member(wrapped, recordName(recKind));
                    if (!recBody) continue;
                    const auto subject = textMember(*recBody, "subject");
                    if (oneOf(prefix(subject), "occurrence|version|revision|proposal|episode")
                        && !prevWireSectionIds.contains(std::string(subject)))
                        staleAssertions.emplace_back(assertions.integer(0), std::string(assertions.text(1)));
                }
                for (const auto &[k, id] : staleAssertions)
                    write(db, "DELETE FROM fact WHERE side=1 AND kind=?1 AND key=?2", k, id);
            }

            struct LegacyOccSeen {
                RowId segment = 0;
                std::string playlist;
                RecordKind kind = Occurrence;
                RowId seq = 0;
                Bytes body;
            };
            struct LegacyCtrlSeen {
                RowId segment = 0;
                RecordKind kind = Version;
                Bytes body;
            };
            std::map<std::string, LegacyOccSeen> legacyOccSeen;
            std::map<std::pair<std::string, RowId>, LegacyCtrlSeen> legacyCtrlSeen;
            std::map<std::string, std::vector<HistoricalSectionRow>> selectedLegacyRetired;
            std::map<std::string, std::vector<ArchiveSnapshotRow>> selectedLegacyActiveFormers;
            {
                Query legacy(db, R"(SELECT segment,playlist,record_kind,seq,body
                    FROM prev_legacy_archive_row ORDER BY pos DESC)");
                while (legacy.next()) {
                    checkCancel();
                    const auto seg = legacy.integer(0);
                    const auto playlist = std::string(legacy.text(1));
                    if (prevManifestPlaylists.contains(playlist)) continue;
                    const auto secIt = prevSectionRetired.find(playlist);
                    if (secIt == prevSectionRetired.end())
                        fail(CoreErrorCode::RecoveryRequired, "Archived row has no held playlist");
                    const bool isRetired = secIt->second;
                    const auto recKind = recordKind(legacy.text(2));
                    if (recKind != Occurrence && recKind != Former && (recKind < Version || recKind > Binding))
                        fail(CoreErrorCode::RecoveryRequired, "Unknown archived section row kind");
                    const auto seq = legacy.integer(3);
                    const auto rawView = legacy.bytes(4);
                    const Bytes rawBody(rawView.begin(), rawView.end());
                    const auto stateIt = prevSectionStates.find(playlist);
                    if (!isRetired) {
                        if (recKind != Former || seq != -1) continue;
                        if (stateIt != prevSectionStates.end()) {
                            std::optional<bool> priorRetired;
                            for (const auto &entry : stateIt->second) {
                                if (entry.segment <= seg) priorRetired = entry.retired;
                            }
                            if (priorRetired && *priorRetired) continue;
                        }
                    } else {
                        if (stateIt != prevSectionStates.end()) {
                            bool superseded = false;
                            for (const auto &entry : stateIt->second) {
                                if (entry.segment > seg && !entry.retired) {
                                    superseded = true;
                                    break;
                                }
                            }
                            if (superseded) continue;
                        }
                        if ((recKind == Former && seq != -1) || (recKind != Former && seq < 0))
                            fail(CoreErrorCode::RecoveryRequired, "Invalid archived section row position");
                    }
                    Value rowVal;
                    try {
                        rowVal = decodeRecord(rawBody);
                        checkRecordShape(recKind, rowVal, Carrier::Mzt, ValueProfile::Muzaiten);
                        checkSemanticRecord(recKind, rowVal);
                    } catch (const CodecError &) {
                        fail(CoreErrorCode::RecoveryRequired, "Invalid archived section row body");
                    }
                    if (recKind == Occurrence || recKind == Former) {
                        const auto occId = std::string(textMember(rowVal, "id"));
                        if (occId.empty())
                            fail(CoreErrorCode::RecoveryRequired, "Invalid archived occurrence identifier");
                        if (!isRetired) {
                            if (const auto stdIt = prevStandardActiveOccs.find(playlist);
                                stdIt != prevStandardActiveOccs.end() && stdIt->second.contains(occId))
                                continue;
                        }
                        if (const auto seen = legacyOccSeen.find(occId); seen != legacyOccSeen.end()) {
                            if (seen->second.segment > seg) continue;
                            if (seen->second.playlist != playlist || seen->second.kind != recKind
                                || seen->second.seq != seq || seen->second.body != rawBody)
                                fail(CoreErrorCode::RecoveryRequired, "Contradictory archived occurrence");
                            continue;
                        }
                        legacyOccSeen.emplace(occId, LegacyOccSeen{seg, playlist, recKind, seq, rawBody});
                    } else {
                        const auto ctrlKey = std::pair{playlist, seq};
                        if (const auto seen = legacyCtrlSeen.find(ctrlKey); seen != legacyCtrlSeen.end()) {
                            if (seen->second.segment > seg) continue;
                            if (seen->second.kind != recKind || seen->second.body != rawBody)
                                fail(CoreErrorCode::RecoveryRequired, "Contradictory archived order history");
                            continue;
                        }
                        legacyCtrlSeen.emplace(ctrlKey, LegacyCtrlSeen{seg, recKind, rawBody});
                    }
                    if (isRetired) selectedLegacyRetired[playlist].push_back({recKind, seq, rawBody});
                    else selectedLegacyActiveFormers[playlist].push_back({recKind, seq, rawBody});
                }
            }

            std::map<std::string, bool> prevRetiredHasRows;
            std::set<std::string> prevHeldOccurrences;
            for (const auto &[_, occSet] : prevStandardActiveOccs) {
                for (const auto &occId : occSet) prevHeldOccurrences.insert(occId);
            }
            for (auto &[playlist, headerBody] : prevSectionHeaders) {
                checkCancel();
                const bool isRetired = prevSectionRetired.at(playlist);
                Query prev(db, "SELECT retired,count,snapshot,generation FROM archive_state WHERE side=1 AND playlist=?1", playlist);
                if (prev.next()) {
                    const bool manifestRetired = prev.integer(0) != 0;
                    const auto count = static_cast<std::uint64_t>(prev.integer(1));
                    const auto snapshot = std::string(prev.text(2));
                    const auto prevGen = std::string(prev.text(3));
                    if (manifestRetired != isRetired)
                        fail(CoreErrorCode::RecoveryRequired, "Archived section manifest disagrees with playlist state");
                    std::vector<ArchiveSnapshotRow> snapRows;
                    {
                        Query rows(db, R"(SELECT record_kind,seq,body FROM archive_row
                            WHERE side=1 AND playlist=?1 AND snapshot=?2)", playlist, snapshot);
                        while (rows.next()) {
                            checkCancel();
                            const auto raw = rows.bytes(2);
                            snapRows.push_back({recordKind(rows.text(0)), rows.integer(1), {raw.begin(), raw.end()}});
                        }
                    }
                    if (snapRows.size() != count)
                        fail(CoreErrorCode::RecoveryRequired, "Archived section snapshot is incomplete or inconsistent");
                    sortArchiveSnapshotRows(snapRows);
                    if (archiveSnapshotDigest(snapRows) != snapshot)
                        fail(CoreErrorCode::RecoveryRequired, "Archived section snapshot digest mismatch");
                    std::vector<HistoricalSectionRow> unitRows;
                    unitRows.reserve(snapRows.size());
                    for (const auto &entry : snapRows) {
                        unitRows.push_back({entry.kind, entry.seq, entry.body});
                        const auto decoded = decodeRecord(entry.body);
                        collectRecIds(entry.kind, decoded, prevCoveredTargets);
                        if (entry.kind == Occurrence || entry.kind == Former) {
                            if (const auto occId = textMember(decoded, "id"); !occId.empty())
                                prevHeldOccurrences.emplace(occId);
                        }
                    }
                    validateArchivedSectionRows(headerBody, isRetired, unitRows, checkCancel,
                        CoreErrorCode::RecoveryRequired, prevHoldsTarget);
                    if (isRetired) prevRetiredHasRows[playlist] = !snapRows.empty();
                    if (isRetired || count > 0) {
                        const auto manifestRaw = encodeArchiveManifest(playlist, isRetired, count, snapshot,
                            prevGen.empty() ? std::string_view(generation) : prevGen);
                        write(db, "INSERT OR IGNORE INTO emit_archive_ext VALUES(?1,?2)",
                            checkpointArchiveManifestKind, ByteView(manifestRaw));
                        emitSnapshotRows(Previous, playlist, snapshot, false);
                    }
                } else if (isRetired) {
                    std::vector<LegacyActiveAncestor> activeAncestors;
                    {
                        Query ancSecs(db, R"(SELECT section_id,header FROM prev_ancestor_section
                            WHERE playlist=?1 AND retired=0 ORDER BY section_id DESC)", playlist);
                        while (ancSecs.next()) {
                            checkCancel();
                            LegacyActiveAncestor anc;
                            anc.header = decodeRecord(ancSecs.bytes(1));
                            Query ancRows(db, R"(SELECT kind,row_id,body FROM prev_ancestor_row
                                WHERE section_id=?1 ORDER BY seq)", ancSecs.integer(0));
                            while (ancRows.next()) {
                                checkCancel();
                                const auto rk = static_cast<RecordKind>(ancRows.integer(0));
                                const auto raw = ancRows.bytes(2);
                                RetiredSourceRow row{rk, std::string(ancRows.text(1)), {raw.begin(), raw.end()}};
                                if (rk == Occurrence) anc.occurrences.push_back(std::move(row));
                                else if (rk == Former) anc.formers.push_back(std::move(row));
                                else anc.controls.push_back(std::move(row));
                            }
                            activeAncestors.push_back(std::move(anc));
                        }
                    }
                    std::vector<HistoricalSectionRow> unitRows;
                    if (const auto it = selectedLegacyRetired.find(playlist); it != selectedLegacyRetired.end())
                        unitRows = std::move(it->second);
                    const bool headerChanged = reconstructLegacyRetiredArchive(playlist, headerBody, unitRows,
                        activeAncestors, prevReferencedTargets, prevProposalCoveredTargets, checkCancel,
                        CoreErrorCode::RecoveryRequired, prevHoldsTarget);
                    if (headerChanged) {
                        const auto updatedSecRaw = encodeNamed(Section, headerBody);
                        write(db, "UPDATE section SET raw=?1 WHERE side=1 AND id=?2 AND kind=19",
                            ByteView(updatedSecRaw), playlist);
                    }
                    std::vector<ArchiveSnapshotRow> archiveRows;
                    archiveRows.reserve(unitRows.size());
                    for (const auto &entry : unitRows) {
                        archiveRows.push_back({entry.kind, entry.seq, entry.body});
                        const auto decoded = decodeRecord(entry.body);
                        collectRecIds(entry.kind, decoded, prevCoveredTargets);
                        if (entry.kind == Occurrence || entry.kind == Former) {
                            if (const auto occId = textMember(decoded, "id"); !occId.empty())
                                prevHeldOccurrences.emplace(occId);
                        }
                    }
                    sortArchiveSnapshotRows(archiveRows);
                    prevRetiredHasRows[playlist] = !archiveRows.empty();
                    const auto snapshot = archiveSnapshotDigest(archiveRows);
                    const auto manifestRaw = encodeArchiveManifest(playlist, true, archiveRows.size(), snapshot, generation);
                    write(db, "INSERT OR IGNORE INTO emit_archive_ext VALUES(?1,?2)",
                        checkpointArchiveManifestKind, ByteView(manifestRaw));
                    for (const auto &entry : archiveRows) {
                        const auto rowRaw = encodeArchiveRow(playlist, snapshot, entry.kind, entry.seq, entry.body);
                        write(db, "INSERT OR IGNORE INTO emit_archive_ext VALUES(?1,?2)",
                            checkpointArchiveRowKind, ByteView(rowRaw));
                    }
                } else if (const auto it = selectedLegacyActiveFormers.find(playlist);
                           it != selectedLegacyActiveFormers.end() && !it->second.empty()) {
                    const auto *sources = member(headerBody, "sources");
                    const auto *srcArr = (sources && !marked(sources) && !std::holds_alternative<std::monostate>(sources->data))
                        ? get<Value::Array>(sources) : nullptr;
                    std::vector<ArchiveSnapshotRow> kept;
                    for (auto &entry : it->second) {
                        const auto body = decodeRecord(entry.body);
                        if (const auto *src = member(member(body, "source"), "source");
                            src && !marked(src) && !std::holds_alternative<std::monostate>(src->data)) {
                            const auto *n = get<std::uint64_t>(src);
                            if (!n || !srcArr || *n >= srcArr->size()) continue;
                        }
                        kept.push_back(std::move(entry));
                    }
                    if (!kept.empty()) {
                        sortArchiveSnapshotRows(kept);
                        std::vector<HistoricalSectionRow> unitRows;
                        unitRows.reserve(kept.size());
                        for (const auto &entry : kept) {
                            unitRows.push_back({entry.kind, entry.seq, entry.body});
                            const auto decoded = decodeRecord(entry.body);
                            collectRecIds(entry.kind, decoded, prevCoveredTargets);
                            if (entry.kind == Occurrence || entry.kind == Former) {
                                if (const auto occId = textMember(decoded, "id"); !occId.empty())
                                    prevHeldOccurrences.emplace(occId);
                            }
                        }
                        validateArchivedSectionRows(headerBody, false, unitRows, checkCancel,
                            CoreErrorCode::RecoveryRequired, prevHoldsTarget);
                        const auto snapshot = archiveSnapshotDigest(kept);
                        const auto manifestRaw = encodeArchiveManifest(playlist, false, kept.size(), snapshot, generation);
                        write(db, "INSERT OR IGNORE INTO emit_archive_ext VALUES(?1,?2)",
                            checkpointArchiveManifestKind, ByteView(manifestRaw));
                        for (const auto &entry : kept) {
                            const auto rowRaw = encodeArchiveRow(playlist, snapshot, entry.kind, entry.seq, entry.body);
                            write(db, "INSERT OR IGNORE INTO emit_archive_ext VALUES(?1,?2)",
                                checkpointArchiveRowKind, ByteView(rowRaw));
                        }
                    }
                }
            }

            {
                std::map<std::string, std::string> checkedListenWitnesses;
                for (const auto &[listenId, occId] : prevListenWitnesses) {
                    checkCancel();
                    Query listenRow(db, "SELECT b.raw FROM fact f JOIN fact_blob b ON b.blob_id=f.blob_id WHERE f.side=1 AND f.kind=?1 AND f.key=?2",
                        rank(Listen), listenId);
                    if (!listenRow.next())
                        fail(CoreErrorCode::RecoveryRequired, "Recovery occurrence has no held listen");
                    const auto wrapped = decodeRecord(listenRow.bytes(0));
                    const auto *listenBody = member(wrapped, "listen");
                    if (!listenBody)
                        fail(CoreErrorCode::RecoveryRequired, "Recovery occurrence has no held listen");
                    const auto *standard = member(*listenBody, "occurrence");
                    if (standard && !marked(standard) && asText(*standard) != occId)
                        fail(CoreErrorCode::RecoveryRequired, "Recovery occurrence disagrees with the standard listen");
                    if (!prevHeldOccurrences.contains(occId))
                        fail(CoreErrorCode::RecoveryRequired, "Recovery occurrence has no held place");
                    const auto [seenIt, seenInserted] = checkedListenWitnesses.try_emplace(listenId, occId);
                    if (!seenInserted && seenIt->second != occId)
                        fail(CoreErrorCode::RecoveryRequired, "Recovery listen has contradictory occurrence witnesses");
                }
            }

            // Ensure every retained passage remains closed in the compacted root,
            // materializing verified standard ancestor sections when needed.
            for (const auto &[_, hist] : prevHistorical) {
                for (const auto &id : hist.definedIds) prevCoveredTargets.insert(id);
            }
            std::set<std::string> prevNeededSectionTargets;
            std::set<std::pair<Carrier, std::string>> prevVisitedWireExt;
            std::set<std::pair<Carrier, std::string>> prevVisitedPassageExt;
            std::set<std::pair<Carrier, std::string>> prevVisitedInertExt;
            for (const auto &[extId, passRaw] : prevPassageExtById) {
                if (const auto wireIt = prevWireExtById.find(extId);
                    wireIt != prevWireExtById.end() && wireIt->second != passRaw) {
                    try {
                        auto earlier = decodeRecord(wireIt->second);
                        auto incoming = decodeRecord(passRaw);
                        joinImmutableRecord(Ext, earlier, incoming);
                    } catch (const CodecError &error) {
                        fail(CoreErrorCode::RecoveryRequired,
                            std::string("Contradictory recovery passage extension: ") + error.what());
                    }
                }
            }
            std::function<void(Carrier, const Value &)> checkPrevExt = [&](Carrier format, const Value &extBody) {
                for (const auto &targetVal : items(member(extBody, "about"))) {
                    checkCancel();
                    const auto target = std::string(asText(targetVal));
                    const auto kind = prefix(target);
                    if (!carrierRequiresTarget(format, kind)) continue;
                    if (oneOf(kind, "occurrence|version|revision|proposal|episode")) {
                        prevNeededSectionTargets.insert(target);
                        continue;
                    }
                    if (kind == "ext") {
                        bool found = false;
                        if (const auto wireIt = prevWireExtById.find(target); wireIt != prevWireExtById.end()) {
                            found = true;
                            if (prevVisitedWireExt.emplace(format, target).second)
                                checkPrevExt(format, decodeRecord(wireIt->second));
                        }
                        if (const auto passIt = prevPassageExtById.find(target); passIt != prevPassageExtById.end()) {
                            found = true;
                            if (prevVisitedPassageExt.emplace(format, target).second)
                                checkPrevExt(format, decodeRecord(passIt->second));
                        }
                        if (const auto inertIt = prevInertExtById.find(target);
                            inertIt != prevInertExtById.end() && !inertIt->second.empty()) {
                            found = true;
                            if (prevVisitedInertExt.emplace(format, target).second) {
                                for (const auto &rawBody : inertIt->second)
                                    checkPrevExt(format, decodeRecord(rawBody));
                            }
                        }
                        if (!found) {
                            fail(CoreErrorCode::RecoveryRequired,
                                "Cannot compact checkpoint losslessly. An extension targets an extension absent from the checkpoint");
                        }
                        continue;
                    }
                    if (!prevHoldsTarget(target))
                        fail(CoreErrorCode::RecoveryRequired,
                            "Cannot compact checkpoint losslessly. An extension targets a record absent from the checkpoint");
                }
            };
            for (const auto &[format, extBody] : prevPassages) {
                if (const auto extId = textMember(extBody, "id"); !extId.empty())
                    prevVisitedPassageExt.emplace(format, std::string(extId));
                checkPrevExt(format, extBody);
            }
            std::set<std::string> prevUncovered;
            for (const auto &target : prevNeededSectionTargets) {
                if (!prevCoveredTargets.contains(target)) prevUncovered.insert(target);
            }
            if (!prevUncovered.empty()) {
                Query ancSecs(db, R"(SELECT a.section_id,a.playlist,a.segment,a.header,d.digest
                    FROM prev_ancestor_section a JOIN prev_segment_digest d USING(segment)
                    WHERE a.retired=0 ORDER BY a.section_id DESC)");
                while (ancSecs.next() && !prevUncovered.empty()) {
                    checkCancel();
                    const auto ancPlaylist = std::string(ancSecs.text(1));
                    const auto hdrIt = prevSectionHeaders.find(ancPlaylist);
                    if (hdrIt == prevSectionHeaders.end()) continue;
                    const auto ancHeaderRawView = ancSecs.bytes(3);
                    const Bytes ancHeaderRaw(ancHeaderRawView.begin(), ancHeaderRawView.end());
                    const auto ancHeader = decodeRecord(ancHeaderRaw);
                    if (textMember(ancHeader, "kind") != textMember(hdrIt->second, "kind")) continue;
                    if (prevSectionRetired.at(ancPlaylist) && !prevRetiredHasRows[ancPlaylist]
                        && textMember(hdrIt->second, "revision") == textMember(ancHeader, "revision"))
                        continue;
                    std::vector<HistoricalSectionRow> ancRows;
                    ancRows.push_back({Section, 0, ancHeaderRaw});
                    std::set<std::string> ancIds;
                    Query rows(db, R"(SELECT seq,kind,body FROM prev_ancestor_row
                        WHERE section_id=?1 ORDER BY seq)", ancSecs.integer(0));
                    while (rows.next()) {
                        checkCancel();
                        const auto rk = static_cast<RecordKind>(rows.integer(1));
                        const auto raw = rows.bytes(2);
                        const Bytes bodyBytes(raw.begin(), raw.end());
                        collectRecIds(rk, decodeRecord(bodyBytes), ancIds);
                        ancRows.push_back({rk, rows.integer(0) + 1, bodyBytes});
                    }
                    bool covers = false;
                    for (const auto &id : ancIds) {
                        if (prevUncovered.contains(id)) {
                            covers = true;
                            break;
                        }
                    }
                    if (!covers) continue;
                    validateHistoricalSection(Carrier::Mlb, ancPlaylist, ancRows, checkCancel,
                        CoreErrorCode::RecoveryRequired, prevHoldsTarget);
                    const auto segDigestHex = std::string(ancSecs.text(4));
                    const auto sectionDigestHex = historicalSectionDigest(segDigestHex, ancPlaylist, ancRows);
                    for (const auto &row : ancRows) {
                        auto payload = object();
                        setMember(payload, "digest", stringValue(sectionDigestHex));
                        setMember(payload, "carrier", stringValue("mlb"));
                        setMember(payload, "record", stringValue(recordName(row.kind)));
                        setMember(payload, "sequence", signedNumber(row.seq));
                        setMember(payload, "body", decodeRecord(row.body));
                        auto ext = object();
                        setMember(ext, "kind", stringValue(checkpointHistoricalSectionKind));
                        setMember(ext, "class", stringValue("private"));
                        Value::Array about;
                        about.push_back(stringValue(ancPlaylist));
                        setMember(ext, "about", Value{std::move(about)});
                        setMember(ext, "value", std::move(payload));
                        const auto rawExt = encodeNamed(Ext, ext);
                        write(db, "INSERT OR IGNORE INTO emit_archive_ext VALUES(?1,?2)",
                            checkpointHistoricalSectionKind, ByteView(rawExt));
                    }
                    for (const auto &id : ancIds) prevUncovered.erase(id);
                }
            }
            if (!prevUncovered.empty())
                fail(CoreErrorCode::RecoveryRequired,
                    "Cannot compact checkpoint losslessly. An extension targets a section record absent from the checkpoint");
        }
        const auto inventoryRows = R"(SELECT cur.kind,b.raw FROM fact cur
            LEFT JOIN fact_blob b ON b.blob_id=cur.blob_id
            WHERE cur.side=?1 AND cur.kind IN (?2,?3,?4,?5))" + wanted + " ORDER BY cur.kind,cur.key";
        Query rows(db, inventoryRows, side, rank(History), rank(Annotation), rank(Link), rank(Collection));
        while (rows.next()) {
            cancel(cancelled);
            if (rows.null(1)) fail(CoreErrorCode::Storage, "A changed checkpoint record has no body");
            const auto kind = static_cast<RecordKind>(rows.integer(0));
            const auto rawBytes = rows.bytes(1);
            if (kind == Link && !containsBytes(rawBytes, "same-listener")) continue;
            const auto record = decodeRecord(rawBytes);
            const auto &body = *member(record, recordName(kind));
            if (const auto group = inventoryKey(kind); !group.empty())
                inventory(group, textMember(body, "id"));
            if (kind == History || kind == Annotation)
                inventory("listeners", textMember(body, "listener"));
            if (kind == Link && textMember(body, "relation") == "same-listener") {
                inventory("listeners", textMember(body, "from"));
                inventory("listeners", textMember(body, "to"));
            }
        }
        Query sections(db, R"(SELECT id FROM section cur WHERE side=?1 AND kind=19
            AND (NOT ?2 OR EXISTS (SELECT 1 FROM changed WHERE id=cur.id)))", side, delta);
        while (sections.next()) inventory("playlists", sections.text(0));
        tx.commit();
    }
    auto header = object();
    setMember(header, "format", stringValue("mlb"));
    setMember(header, "version", number(1));
    setMember(header, "draft", number(6));
    setMember(header, "profile", stringValue("private"));
    setMember(header, "generation", stringValue(manifest.segments.back().generation));
    setMember(header, "frontier", checkpointFrontier(manifest));
    auto extensionsHeader = object();
    setMember(extensionsHeader, checkpointListenerMember, stringValue(manifest.localListener));
    setMember(header, "extensions", std::move(extensionsHeader));
    setMember(header, "origin", stringValue(manifest.lineage.coreOrigin));
    setMember(header, "created_at", number(manifest.capturedAtMs));
    if (base) {
        auto parent = object();
        setMember(parent, "generation", stringValue(base->generation));
        setMember(parent, "sha256", Value{Bytes(base->digest.begin(), base->digest.end())});
        setMember(header, "base", std::move(parent));
    }
    auto coverage = object();
    setMember(coverage, "current_state", stringValue("complete"));
    setMember(coverage, "causal_history", stringValue("partial"));
    setMember(header, "coverage", std::move(coverage));
    auto lists = object();
    std::size_t inventorySize = 0;
    for (const auto group : inventoryKeys) {
        Value::Array ids;
        Query rows(db, "SELECT id FROM inventory WHERE grouping=?1 ORDER BY id", group);
        while (rows.next()) {
            cancel(cancelled);
            inventorySize += rows.text(0).size() + 2;
            if (inventorySize > maxFrameBytes / 2)
                fail(CoreErrorCode::ResourceRefused, "Checkpoint header inventory exceeds its frame budget");
            ids.push_back(stringValue(rows.text(0)));
        }
        setMember(lists, group, Value{std::move(ids)});
    }
    setMember(header, "inventory", std::move(lists));
    DocumentWriter writer(output, Carrier::Mlb);
    writer.add(Header, encodeNamed(Header, header));
    for (const auto &sql : {sharedRows, extensions, sectionRows}) {
        Query rows(db, sql, side);
        while (rows.next()) {
            cancel(cancelled);
            if (rows.null(1)) fail(CoreErrorCode::Storage, "A changed checkpoint record has no body");
            writer.add(static_cast<RecordKind>(rows.integer(0)), rows.bytes(1));
        }
    }
    const auto digest = writer.finish();
    metrics.decodedBytes = writer.decodedBytes();
    return digest;
}

}
