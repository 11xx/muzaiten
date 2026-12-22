#include "indexer/FeaturesPack.h"

#include "app/StoreGeneration.h"
#include "db/SqlUtil.h"
#include "features/FeatureStoreLock.h"
#include "fs/FilePublish.h"
#include "indexer/DspVersion.h"
#include "native/Json.h"
#include "native/SqliteDb.h"
#include "native/Utf8.h"

#include <QJsonDocument>
#include <QSet>

#include <array>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

using muzaiten::native::Json;

constexpr std::array<const char *, 9> kScalarKeys{{
    "tempo_bpm", "loudness_lufs", "loudness_std_db",
    "spectral_centroid_mean_hz", "spectral_centroid_std_hz",
    "spectral_flatness_mean", "zero_crossing_rate",
    "onset_rate_hz", "energy",
}};

std::string toStdString(const QString &s)
{
    const QByteArray utf8 = s.toUtf8();
    return std::string(utf8.constData(), static_cast<std::size_t>(utf8.size()));
}

QString toQString(std::string_view sv)
{
    return QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size()));
}

[[noreturn]] void fail(int code, const QString &message)
{
    throw FeaturesPack::Error(code, message);
}

void exactKeys(const Json &object, const std::set<std::string> &keys)
{
    for (auto it = object.begin(); it != object.end(); ++it) {
        if (!keys.contains(it.key())) {
            fail(2, QStringLiteral("Unknown pack key: %1.").arg(toQString(it.key())));
        }
    }
    for (const std::string &key : keys) {
        if (!object.contains(key)) {
            fail(2, QStringLiteral("Missing pack key: %1.").arg(toQString(key)));
        }
    }
}

// JSON parsers silently collapse duplicate keys. Check the validated source before using it.
void uniqueKeys(std::string_view bytes)
{
    std::vector<std::set<std::string>> objects;
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        if (bytes[i] == '{') {
            objects.emplace_back();
        } else if (bytes[i] == '}') {
            if (!objects.empty()) objects.pop_back();
        } else if (bytes[i] == '"') {
            const std::size_t start = i++;
            while (i < bytes.size() && bytes[i] != '"') {
                if (bytes[i] == '\\') {
                    ++i;
                }
                ++i;
            }
            std::size_t next = i + 1;
            while (next < bytes.size() && (bytes[next] == ' ' || bytes[next] == '\t'
                                           || bytes[next] == '\r')) {
                ++next;
            }
            if (next < bytes.size() && bytes[next] == ':' && !objects.empty()) {
                auto parsedKey = muzaiten::native::parseJson(bytes.substr(start, i - start + 1));
                const std::string key = (parsedKey && parsedKey->is_string())
                    ? parsedKey->get<std::string>()
                    : std::string{};
                if (objects.back().contains(key)) {
                    fail(2, QStringLiteral("Duplicate pack key: %1.").arg(toQString(key)));
                }
                objects.back().insert(key);
            }
        }
    }
}

Json parseObject(std::string_view line)
{
    if (static_cast<qint64>(line.size()) > FeaturesPack::MaximumLineBytes) {
        fail(2, QStringLiteral("Pack line exceeds 16 KiB."));
    }
    if (!muzaiten::native::isValidUtf8(line)) {
        fail(2, QStringLiteral("Each pack line must be a complete UTF-8 JSON object."));
    }
    auto document = muzaiten::native::parseJson(line, static_cast<std::size_t>(FeaturesPack::MaximumLineBytes));
    if (!document || !document->is_object()) {
        fail(2, QStringLiteral("Each pack line must be a complete UTF-8 JSON object."));
    }
    uniqueKeys(line);
    return std::move(*document);
}

bool validHash(std::string_view hash)
{
    if (hash.size() != 64) {
        return false;
    }
    for (char ch : hash) {
        if (!(ch >= '0' && ch <= '9') && !(ch >= 'a' && ch <= 'f')) {
            return false;
        }
    }
    return true;
}

void validateToken(const Json &value)
{
    if (!value.is_string()) {
        fail(2, QStringLiteral("Extractor and version must be 1 to 128 ASCII token characters."));
    }
    const std::string &token = value.get_ref<const std::string &>();
    if (token.empty() || token.size() > 128) {
        fail(2, QStringLiteral("Extractor and version must be 1 to 128 ASCII token characters."));
    }
    for (char ch : token) {
        if (!(ch >= 'a' && ch <= 'z') && !(ch >= 'A' && ch <= 'Z')
            && !(ch >= '0' && ch <= '9') && ch != '-' && ch != '_' && ch != '.') {
            fail(2, QStringLiteral("Invalid extractor or version token."));
        }
    }
}

bool validScalar(std::string_view key, const Json &scalar)
{
    if (scalar.is_null()) {
        return true;
    }
    if (!scalar.is_number()) {
        return false;
    }
    const double number = scalar.get<double>();
    const bool unitInterval = key == "spectral_flatness_mean"
        || key == "zero_crossing_rate" || key == "energy";
    return std::isfinite(number)
        && (key == "loudness_lufs" || number >= 0.0) && (!unitInterval || number <= 1.0);
}

void validateRecord(const Json &record)
{
    exactKeys(record, {"decode_hash", "extractor", "version", "scalars"});
    const Json &hashVal = record.at("decode_hash");
    if (!hashVal.is_string() || !validHash(hashVal.get_ref<const std::string &>())) {
        fail(2, QStringLiteral("decode_hash must be a lowercase SHA-256 hex string."));
    }
    validateToken(record.at("extractor"));
    validateToken(record.at("version"));
    const Json &scalars = record.at("scalars");
    if (!scalars.is_object()) {
        fail(2, QStringLiteral("Pack scalars must be an object."));
    }
    std::set<std::string> expectedScalars;
    for (const char *k : kScalarKeys) expectedScalars.insert(k);
    exactKeys(scalars, expectedScalars);
    for (const char *key : kScalarKeys) {
        if (!validScalar(key, scalars.at(key))) {
            fail(2, QStringLiteral("Invalid scalar value: %1.").arg(toQString(key)));
        }
    }
}

std::vector<Json> readPack(const QString &path)
{
    const std::string fsPath = toStdString(path);
    const int fd = ::open(fsPath.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        fail(4, QStringLiteral("Could not open feature pack."));
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        fail(4, QStringLiteral("Could not open feature pack."));
    }
    if (st.st_size > FeaturesPack::MaximumBytes) {
        ::close(fd);
        fail(2, QStringLiteral("Feature pack exceeds 64 MiB."));
    }
    std::string bytes;
    if (st.st_size > 0) {
        bytes.reserve(static_cast<std::size_t>(st.st_size));
    }
    char buf[16384];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n > 0) {
            bytes.append(buf, static_cast<std::size_t>(n));
            if (static_cast<qint64>(bytes.size()) > FeaturesPack::MaximumBytes) {
                ::close(fd);
                fail(2, QStringLiteral("Pack must fit within 64 MiB and end with a newline."));
            }
            continue;
        }
        if (n == 0) break;
        if (errno == EINTR) continue;
        ::close(fd);
        fail(4, QStringLiteral("Could not read feature pack."));
    }
    ::close(fd);
    if (bytes.empty() || bytes.back() != '\n') {
        fail(2, QStringLiteral("Pack must fit within 64 MiB and end with a newline."));
    }
    std::size_t offset = 0;
    const auto nextLine = [&]() {
        const std::size_t end = bytes.find('\n', offset);
        const std::string_view line(bytes.data() + offset, end - offset);
        offset = end + 1;
        return parseObject(line);
    };
    const Json header = nextLine();
    exactKeys(header, {"format", "version", "records"});
    const Json &verVal = header.at("version");
    if (muzaiten::native::getString(header, "format") != "muzaiten-features-pack"
        || !verVal.is_number() || verVal.get<double>() != 1.0) {
        fail(2, QStringLiteral("Unsupported feature-pack format or version; expected muzaiten-features-pack v1."));
    }
    const Json &countVal = header.at("records");
    const double number = countVal.is_number() ? countVal.get<double>() : -1.0;
    if (!countVal.is_number() || number < 0 || number > FeaturesPack::MaximumRecords || std::floor(number) != number) {
        fail(2, QStringLiteral("Pack record count must be an integer from 0 to %1.").arg(FeaturesPack::MaximumRecords));
    }
    std::vector<Json> records;
    std::set<std::string> hashes;
    while (offset < bytes.size()) {
        if (static_cast<int>(records.size()) >= FeaturesPack::MaximumRecords
            || static_cast<int>(records.size()) >= static_cast<int>(number)) {
            fail(2, QStringLiteral("Pack has more records than declared or allowed."));
        }
        Json record = nextLine();
        validateRecord(record);
        const std::string &hash = record.at("decode_hash").get_ref<const std::string &>();
        if (!hashes.insert(hash).second) {
            fail(2, QStringLiteral("Duplicate pack decode_hash."));
        }
        records.push_back(std::move(record));
    }
    if (static_cast<int>(records.size()) != static_cast<int>(number)) {
        fail(2, QStringLiteral("Pack record count does not match its header."));
    }
    return records;
}

class Connection final {
public:
    explicit Connection(const QString &path)
        : m_path(path)
    {
    }
    ~Connection()
    {
        db.close();
    }
    void open(bool readOnly)
    {
        db.close();
        muzaiten::native::SqliteOpenOptions opts;
        opts.readOnly = readOnly;
        opts.createIfMissing = !readOnly;
        opts.walMode = false;
        opts.foreignKeys = false;
        opts.synchronousNormal = false;
        opts.busyTimeoutMs = 5000;
        auto opened = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(m_path), opts);
        if (!opened) {
            fail(4, QStringLiteral("Could not open feature store: %1").arg(SqlUtil::fromUtf8(opened.error())));
        }
        db = std::move(*opened);
    }
    QString m_path;
    muzaiten::native::SqliteDb db;
};

muzaiten::native::SqliteStmt prepareOrFail(const muzaiten::native::SqliteDb &db, std::string_view sql)
{
    auto stmt = db.prepare(sql);
    if (!stmt) {
        fail(4, QStringLiteral("Feature pack SQL failed: %1").arg(SqlUtil::fromUtf8(stmt.error())));
    }
    return std::move(*stmt);
}

bool stepOrFail(muzaiten::native::SqliteStmt &stmt)
{
    auto row = stmt.step();
    if (!row) {
        fail(4, QStringLiteral("Feature pack SQL failed: %1").arg(SqlUtil::fromUtf8(row.error())));
    }
    return *row;
}

void execOrFail(muzaiten::native::SqliteStmt &stmt)
{
    if (auto res = stmt.exec(); !res) {
        fail(4, QStringLiteral("Feature pack SQL failed: %1").arg(SqlUtil::fromUtf8(res.error())));
    }
}

// A content group seen through its representative, the lexicographically first
// successful path. `record` is that file's own per-file analysis, so its scalars
// always describe the audio behind `hash`, whichever file filled the group row.
struct Group {
    qint64 id;
    std::string hash;
    bool currentFeatures;
    bool hasAnalysis;
    bool validAnalysis;
    Json record;
};

std::vector<Group> loadGroups(const muzaiten::native::SqliteDb &db)
{
    auto schema = prepareOrFail(db, "SELECT value FROM meta WHERE key = 'schema_version'");
    if (!stepOrFail(schema) || schema.columnText(0) != "5") {
        fail(2, QStringLiteral("Feature packs require schema 5; run refresh with this binary first."));
    }
    std::string ffCols;
    for (std::size_t i = 0; i < kScalarKeys.size(); ++i) {
        if (i > 0) ffCols += ", ";
        ffCols += "ff.";
        ffCols += kScalarKeys[i];
    }
    const std::string sql =
        "SELECT r.content_group_id, f.decode_hash, feat.version = ?, ff.path IS NOT NULL, ff.extractor, ff.version, "
        + ffCols +
        " FROM (SELECT content_group_id, MIN(path) AS path FROM files"
        "       WHERE status = 'ok' AND content_group_id IS NOT NULL GROUP BY content_group_id) r"
        " JOIN files f ON f.path = r.path"
        " LEFT JOIN features feat ON feat.content_group_id = r.content_group_id"
        " LEFT JOIN file_features ff ON ff.path = r.path"
        " ORDER BY f.decode_hash, r.content_group_id";
    auto query = prepareOrFail(db, sql);
    query.bind(1, std::string_view(Dsp::kDspVersion));
    std::vector<Group> groups;
    while (stepOrFail(query)) {
        const std::string hash = query.columnText(1);
        bool valid = validHash(hash);
        Json scalars = Json::object();
        for (std::size_t i = 0; i < kScalarKeys.size(); ++i) {
            const int col = static_cast<int>(i) + 6;
            Json scalar = nullptr;
            if (!query.columnIsNull(col)) {
                bool ok = false;
                const double number = SqlUtil::columnString(query, col).toDouble(&ok);
                if (ok && std::isfinite(number)) {
                    scalar = number;
                } else {
                    valid = false;
                }
            }
            valid = valid && validScalar(kScalarKeys[i], scalar);
            scalars[kScalarKeys[i]] = std::move(scalar);
        }
        groups.push_back(Group{
            query.columnInt64(0),
            hash,
            query.columnInt(2) != 0,
            query.columnInt(3) != 0,
            valid,
            Json{
                {"decode_hash", hash},
                {"extractor", query.columnText(4)},
                {"version", query.columnText(5)},
                {"scalars", std::move(scalars)},
            },
        });
    }
    return groups;
}

bool compatible(const Json &record)
{
    return muzaiten::native::getString(record, "extractor") == "muzaiten-dsp"
        && muzaiten::native::getString(record, "version") == std::string_view(Dsp::kDspVersion);
}

void writePack(const QString &path, const std::vector<Json> &records, bool replace, bool dryRun)
{
    if (static_cast<int>(records.size()) > FeaturesPack::MaximumRecords) {
        fail(2, QStringLiteral("Feature pack would exceed its size limits; nothing was written."));
    }
    std::error_code ec;
    const auto st = std::filesystem::symlink_status(std::filesystem::path(toStdString(path)), ec);
    const bool isSymLink = !ec && std::filesystem::is_symlink(st);
    const bool exists = !ec && std::filesystem::exists(st);
    const bool isFile = !ec && std::filesystem::is_regular_file(st);
    if (isSymLink || (exists && (!replace || !isFile))) {
        fail(2, QStringLiteral("Export needs a regular file destination and --replace to overwrite it."));
    }
    std::string bytes = muzaiten::native::dumpJson(Json{
        {"format", "muzaiten-features-pack"},
        {"version", 1},
        {"records", static_cast<int64_t>(records.size())},
    }) + '\n';
    for (const Json &record : records) {
        validateRecord(record);
        const std::string line = muzaiten::native::dumpJson(record) + '\n';
        if (static_cast<qint64>(line.size()) - 1 > FeaturesPack::MaximumLineBytes
            || static_cast<qint64>(bytes.size() + line.size()) > FeaturesPack::MaximumBytes) {
            fail(2, QStringLiteral("Feature pack would exceed its size limits; nothing was written."));
        }
        bytes += line;
    }
    if (!dryRun) {
        const QByteArray payload(bytes.data(), static_cast<qsizetype>(bytes.size()));
        const FilePublish::Outcome outcome = FilePublish::publish(path, payload, replace);
        if (outcome == FilePublish::Outcome::Exists) {
            fail(2, QStringLiteral("Export needs a regular file destination and --replace to overwrite it."));
        }
        if (outcome == FilePublish::Outcome::Failed) {
            fail(4, QStringLiteral("Could not atomically write feature pack."));
        }
    }
}

void adopt(muzaiten::native::SqliteDb &db, const std::vector<std::pair<qint64, Json>> &rows)
{
    auto tx = muzaiten::native::SqliteTransaction::begin(db, muzaiten::native::SqliteTransaction::Mode::Deferred);
    if (!tx) {
        fail(4, QStringLiteral("Could not begin feature pack import."));
    }
    std::string cols;
    std::string updates;
    for (std::size_t i = 0; i < kScalarKeys.size(); ++i) {
        if (i > 0) {
            cols += ", ";
            updates += ", ";
        }
        cols += kScalarKeys[i];
        updates += kScalarKeys[i];
        updates += " = excluded.";
        updates += kScalarKeys[i];
    }
    const bool recordSource = db.hasTable("analysis_scalar_adoptions");
    std::optional<muzaiten::native::SqliteStmt> source;
    if (recordSource) {
        source.emplace(prepareOrFail(db,
            "INSERT OR REPLACE INTO analysis_scalar_adoptions(content_group_id, path, file_version)"
            " SELECT f.content_group_id, f.path, s.file_version FROM files f"
            " JOIN analysis_file_sources s ON s.path = f.path"
            " WHERE f.content_group_id = ? AND f.decode_hash = ? AND f.status = 'ok'"
            " AND f.path = (SELECT MIN(path) FROM files WHERE content_group_id = f.content_group_id AND status = 'ok')"));
    }
    auto query = prepareOrFail(db,
        "INSERT INTO features(content_group_id, " + cols + ", extractor, version) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
        "ON CONFLICT(content_group_id) DO UPDATE SET " + updates
        + ", extractor = excluded.extractor, version = excluded.version");
    for (const auto &row : rows) {
        query.resetAndClear();
        query.bind(1, row.first);
        const Json &scalars = row.second.at("scalars");
        for (std::size_t i = 0; i < kScalarKeys.size(); ++i) {
            const Json &value = scalars.at(kScalarKeys[i]);
            const int bindIdx = static_cast<int>(i) + 2;
            if (value.is_null()) {
                query.bindNull(bindIdx);
            } else {
                query.bind(bindIdx, value.get<double>());
            }
        }
        query.bind(11, std::string_view(row.second.at("extractor").get_ref<const std::string &>()));
        query.bind(12, std::string_view(row.second.at("version").get_ref<const std::string &>()));
        execOrFail(query);
        if (recordSource) {
            source->resetAndClear();
            source->bind(1, row.first);
            source->bind(2, std::string_view(row.second.at("decode_hash").get_ref<const std::string &>()));
            execOrFail(*source);
        }
    }
    source.reset();
    if (!tx->commit()) {
        fail(4, QStringLiteral("Could not commit feature pack import."));
    }
}

void writeStdoutLine(std::string_view line)
{
    if (!line.empty()) {
        std::fwrite(line.data(), 1, line.size(), stdout);
    }
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

} // namespace

namespace FeaturesPack {

Error::Error(int code, const QString &message) : std::runtime_error(message.toStdString()), m_code(code) {}

QString contentsDescription()
{
    return QStringLiteral("Lists a content hash for every exported recording in this library; "
                          "anyone with the same audio can tell you have it. "
                          "No taste, history, paths, filenames, ratings, timestamps or embeddings.");
}

QJsonObject run(QStringList arguments)
{
    if (arguments.size() < 2) {
        fail(2, QStringLiteral("pack requires export|import FILE [--features PATH] [--dry-run] [--replace] [--json]."));
    }
    const QString operation = arguments.takeFirst();
    if (operation != QLatin1String("export") && operation != QLatin1String("import")) {
        fail(2, QStringLiteral("pack requires export or import."));
    }
    const QString path = arguments.takeFirst();
    if (path.isEmpty() || path.startsWith(u'-')) {
        fail(2, QStringLiteral("pack requires a local file path."));
    }
    QString featuresPath;
    bool dryRun = false;
    bool replace = false;
    bool json = false;
    for (qsizetype i = 0; i < arguments.size(); ++i) {
        const QString option = arguments.at(i);
        if (option == QLatin1String("--features") && i + 1 < arguments.size()) {
            featuresPath = arguments.at(++i);
            if (featuresPath.isEmpty() || featuresPath.startsWith(u'-')) {
                fail(2, QStringLiteral("pack --features needs a path."));
            }
        } else if (option == QLatin1String("--dry-run")) {
            dryRun = true;
        } else if (option == QLatin1String("--replace")) {
            replace = true;
        } else if (option == QLatin1String("--json")) {
            json = true;
        } else {
            fail(2, QStringLiteral("Unknown pack option: %1.").arg(option));
        }
    }
    const auto generation = StoreGeneration::process({featuresPath}, StoreGeneration::DomainSelection::Unavailable);
    // Validate all input before even opening the store. Rejections cannot migrate it.
    const std::vector<Json> incoming = operation == QLatin1String("import") ? readPack(path) : std::vector<Json>{};
    if (featuresPath.isEmpty()) {
        featuresPath = generation.features();
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(std::filesystem::path(toStdString(featuresPath)), ec)) {
        fail(4, QStringLiteral("Feature store is absent; run refresh first."));
    }
    const QString storePath = FeatureStoreLock::identity(featuresPath);
    if (storePath.isEmpty()) {
        fail(4, QStringLiteral("Feature store path cannot be resolved."));
    }
    const std::string storeStr = toStdString(storePath);
    const std::filesystem::path packFs(toStdString(path));
    const std::filesystem::path packParent = packFs.has_parent_path() && !packFs.parent_path().empty()
        ? packFs.parent_path()
        : std::filesystem::path(".");
    std::error_code parentEc;
    const std::filesystem::path canonParent = std::filesystem::canonical(packParent, parentEc);
    const std::string packPath = (!parentEc && !canonParent.empty())
        ? (canonParent / packFs.filename()).string()
        : packFs.string();
    std::error_code fileEc;
    const std::filesystem::path canonPackFile = std::filesystem::canonical(packFs, fileEc);
    const std::string packCanonical = (!fileEc && !canonPackFile.empty()) ? canonPackFile.string() : std::string{};
    for (const char *suffix : {"", ".lock", "-wal", "-shm", "-journal"}) {
        const std::string storeCandidate = storeStr + suffix;
        if (operation == QLatin1String("export")
            && (packPath == storeCandidate || (!packCanonical.empty() && packCanonical == storeCandidate))) {
            fail(2, QStringLiteral("Export destination must not be the feature store or its sidecars."));
        }
    }
    // Taken on the canonical identity, so every spelling of the store shares one writer lock.
    FeatureStoreLock::FileLock lock(FeatureStoreLock::lockPath(storePath));
    if (!lock.tryLock(0)) {
        fail(5, QStringLiteral("Feature store is busy."));
    }
    Connection connection(featuresPath);
    connection.open(true);
    const std::vector<Group> groups = loadGroups(connection.db);
    Json report{
        {"format", "muzaiten-features-pack"},
        {"version", 1},
        {"operation", toStdString(operation)},
        {"dry_run", dryRun},
        {"replace", replace},
        {"contents", toStdString(contentsDescription())},
    };
    int skipped = 0;
    int mismatched = 0;
    int incompatible = 0;
    int existing = 0;
    int invalid = 0;
    int adopted = 0;
    if (!json) {
        writeStdoutLine(toStdString(contentsDescription()));
    }
    if (operation == QLatin1String("export")) {
        std::vector<Json> records;
        std::set<std::string> hashes;
        for (const Group &group : groups) {
            if (!group.hasAnalysis || !compatible(group.record)) {
                ++skipped;
                continue;
            }
            if (!group.validAnalysis) {
                ++invalid;
                ++skipped;
                continue;
            }
            if (!hashes.insert(group.hash).second) {
                fail(4, QStringLiteral("Feature store has ambiguous representative hashes; run refresh first."));
            }
            records.push_back(group.record);
        }
        writePack(path, records, replace, dryRun);
        report["records"] = static_cast<int64_t>(records.size());
        report["exported"] = static_cast<int64_t>(records.size());
        report["invalid"] = invalid;
    } else {
        std::unordered_map<std::string, std::vector<const Group *>> byHash;
        for (const Group &group : groups) {
            byHash[group.hash].push_back(&group);
        }
        std::vector<std::pair<qint64, Json>> rows;
        std::set<qint64> matchingGroups;
        std::set<std::string> compatibleHashes;
        for (const Json &record : incoming) {
            if (!compatible(record)) {
                ++incompatible;
                ++mismatched;
                continue;
            }
            const std::string &hash = record.at("decode_hash").get_ref<const std::string &>();
            compatibleHashes.insert(hash);
            const auto it = byHash.find(hash);
            if (it == byHash.end() || it->second.size() != 1) {
                ++mismatched;
                continue;
            }
            const Group &group = *it->second.front();
            matchingGroups.insert(group.id);
            // Stale rows never enter scoring; only a current row is analysis worth keeping.
            if (group.currentFeatures && !replace) {
                ++existing;
                ++skipped;
                continue;
            }
            rows.emplace_back(group.id, record);
        }
        adopted = static_cast<int>(rows.size());
        report["records"] = static_cast<int64_t>(incoming.size());
        report["destination_groups"] = static_cast<int64_t>(groups.size());
        report["destination_unmatched_groups"] = static_cast<int64_t>(groups.size() - matchingGroups.size());
        {
            auto files = prepareOrFail(connection.db, "SELECT decode_hash FROM files");
            int fileCount = 0;
            int unmatchedFiles = 0;
            while (stepOrFail(files)) {
                ++fileCount;
                if (!compatibleHashes.contains(files.columnText(0))) {
                    ++unmatchedFiles;
                }
            }
            report["destination_files"] = fileCount;
            report["destination_unmatched_files"] = unmatchedFiles;
        }
        if (!dryRun && !rows.empty()) {
            connection.db.close();
            connection.open(false);
            adopt(connection.db, rows);
        }
    }
    report["adopted"] = adopted;
    report["skipped"] = skipped;
    report["mismatched"] = mismatched;
    report["incompatible"] = incompatible;
    report["existing"] = existing;
    const std::string reportJson = muzaiten::native::dumpJson(report);
    if (json) {
        writeStdoutLine(reportJson);
    } else {
        std::string line = toStdString(operation) + (dryRun ? " preview" : "")
            + ": records=" + std::to_string(muzaiten::native::getInt64(report, "records", 0))
            + " adopted=" + std::to_string(adopted)
            + " skipped=" + std::to_string(skipped)
            + " mismatched=" + std::to_string(mismatched)
            + " incompatible=" + std::to_string(incompatible)
            + " existing=" + std::to_string(existing);
        if (operation == QLatin1String("export")) {
            line += " invalid=" + std::to_string(invalid);
        }
        writeStdoutLine(line);
        if (operation == QLatin1String("import")) {
            const std::string destLine = "Destination: groups=" + std::to_string(groups.size())
                + " unmatched_groups=" + std::to_string(muzaiten::native::getInt64(report, "destination_unmatched_groups", 0))
                + " files=" + std::to_string(muzaiten::native::getInt64(report, "destination_files", 0))
                + " unmatched_files=" + std::to_string(muzaiten::native::getInt64(report, "destination_unmatched_files", 0));
            writeStdoutLine(destLine);
        }
    }
    return QJsonDocument::fromJson(QByteArray(reportJson.data(), static_cast<qsizetype>(reportJson.size()))).object();
}

} // namespace FeaturesPack
