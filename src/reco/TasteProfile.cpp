#include "reco/TasteProfile.h"

#include "app/AppPaths.h"
#include "core/GenreTags.h"
#include "features/FeatureStoreLock.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Utf8.h"
#include "reco/TrackScorer.h"

#include <QSet>

#include <algorithm>
#include <cerrno>
#include <cmath>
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

std::string toStdString(const QString &s)
{
    const QByteArray utf8 = s.toUtf8();
    return std::string(utf8.constData(), static_cast<std::size_t>(utf8.size()));
}

QString toQString(std::string_view sv)
{
    return QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size()));
}

bool reject(QString *error, const QString &message)
{
    *error = message;
    return false;
}

bool keys(const Json &object, const std::set<std::string> &required,
          const std::set<std::string> &optional, QString *error)
{
    for (auto it = object.begin(); it != object.end(); ++it) {
        if (!required.contains(it.key()) && !optional.contains(it.key())) {
            return reject(error, QStringLiteral("Unknown taste profile key: %1.").arg(toQString(it.key())));
        }
    }
    for (const std::string &key : required) {
        if (!object.contains(key)) {
            return reject(error, QStringLiteral("Missing taste profile key: %1.").arg(toQString(key)));
        }
    }
    return true;
}

bool document(const QByteArray &bytes, Json *object, QString *error)
{
    const std::string_view raw(bytes.constData(), static_cast<std::size_t>(bytes.size()));
    if (!muzaiten::native::isValidUtf8(raw)) {
        return reject(error, QStringLiteral("Taste profile must be a complete UTF-8 JSON object."));
    }
    auto parsed = muzaiten::native::parseJson(raw, static_cast<std::size_t>(TasteProfiles::MaximumStoreBytes));
    if (!parsed || !parsed->is_object()) {
        return reject(error, QStringLiteral("Taste profile must be a complete UTF-8 JSON object."));
    }
    // Decode key tokens so escaped spellings cannot bypass duplicate detection.
    std::vector<std::set<std::string>> stack;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '{') {
            stack.emplace_back();
        } else if (raw[i] == '}') {
            if (!stack.empty()) stack.pop_back();
        } else if (raw[i] == '"') {
            const std::size_t start = i++;
            while (i < raw.size() && raw[i] != '"') {
                if (raw[i] == '\\') {
                    ++i;
                }
                ++i;
            }
            std::size_t next = i + 1;
            while (next < raw.size() && (raw[next] == ' ' || raw[next] == '\t'
                                         || raw[next] == '\r' || raw[next] == '\n')) {
                ++next;
            }
            if (next < raw.size() && raw[next] == ':' && !stack.empty()) {
                auto parsedKey = muzaiten::native::parseJson(raw.substr(start, i - start + 1));
                const std::string key = (parsedKey && parsedKey->is_string())
                    ? parsedKey->get<std::string>()
                    : std::string{};
                if (stack.back().contains(key)) {
                    return reject(error, QStringLiteral("Duplicate taste profile key: %1.").arg(toQString(key)));
                }
                stack.back().insert(key);
            }
        }
    }
    *object = std::move(*parsed);
    return true;
}

bool genreLabel(const QString &label)
{
    const std::string labelStd = label.toStdString();
    if (label.isEmpty() || label.size() > 100 || labelStd != GenreTags::folded(labelStd)
        || GenreTags::isNonGenre(labelStd)) {
        return false;
    }
    // Letters, numbers and combining marks (Thai, Indic and decomposed
    // accents), plus the punctuation common genre names carry.
    constexpr std::u32string_view punctuation = U" -&'\u2019.()";
    for (const char32_t codePoint : label.toUcs4()) {
        const QChar::Category category = QChar::category(codePoint);
        if (!QChar::isLetterOrNumber(codePoint) && category != QChar::Mark_NonSpacing
            && category != QChar::Mark_SpacingCombining
            && punctuation.find(codePoint) == std::u32string_view::npos) {
            return false;
        }
    }
    return true;
}

bool shares(const Json &value, bool genres, QMap<QString, double> *result, QString *error)
{
    if (!value.is_object() || value.size() > 256) {
        return reject(error, QStringLiteral("Taste shares must be an object with at most 256 buckets."));
    }
    double total = 0.0;
    for (auto it = value.begin(); it != value.end(); ++it) {
        const QString label = toQString(it.key());
        bool valid = genreLabel(label);
        if (!genres) {
            bool ok = false;
            const int decade = label.toInt(&ok);
            valid = ok && decade >= 1000 && decade <= 2990 && decade % 10 == 0
                && label == QString::number(decade);
        }
        const bool isNum = it.value().is_number();
        const double share = isNum ? it.value().get<double>() : 0.0;
        if (!valid || !isNum || !std::isfinite(share) || share <= 0.0 || share > 1.0) {
            return reject(error, QStringLiteral("Invalid taste share bucket."));
        }
        total += share;
        result->insert(label, share);
    }
    if (!value.empty() && std::abs(total - 1.0) > 0.000001) {
        return reject(error, QStringLiteral("Taste shares must sum to 1."));
    }
    return true;
}

Json jsonNumber(double value)
{
    if (std::isfinite(value) && std::trunc(value) == value
        && value >= -9007199254740992.0 && value <= 9007199254740992.0) {
        return static_cast<std::int64_t>(value);
    }
    return value;
}

Json objectFor(const TasteProfile &profile)
{
    Json genres = Json::object();
    for (auto it = profile.genres.begin(); it != profile.genres.end(); ++it) {
        genres[toStdString(it.key())] = jsonNumber(it.value());
    }
    Json features = Json::object();
    for (auto it = profile.features.begin(); it != profile.features.end(); ++it) {
        features[toStdString(it.key())] = Json{
            {"q25", jsonNumber(it->q25)},
            {"q50", jsonNumber(it->q50)},
            {"q75", jsonNumber(it->q75)},
        };
    }
    Json object{
        {"format", "muzaiten-taste-profile"},
        {"version", 1},
        {"genres", std::move(genres)},
        {"features", std::move(features)},
    };
    if (!profile.decades.isEmpty()) {
        Json decades = Json::object();
        for (auto it = profile.decades.begin(); it != profile.decades.end(); ++it) {
            decades[toStdString(it.key())] = jsonNumber(it.value());
        }
        object["decades"] = std::move(decades);
    }
    return object;
}

std::string serializeIndented(const Json &object)
{
    const std::string dumped = muzaiten::native::dumpJson(object, 4);
    std::string out;
    out.reserve(dumped.size() + 16);
    std::size_t lineStart = 0;
    while (lineStart < dumped.size()) {
        const std::size_t nl = dumped.find('\n', lineStart);
        const std::size_t lineEnd = nl == std::string::npos ? dumped.size() : nl;
        const std::string_view line(dumped.data() + lineStart, lineEnd - lineStart);
        std::size_t indent = 0;
        while (indent < line.size() && line[indent] == ' ') {
            ++indent;
        }
        if (line.ends_with(": {}")) {
            out.append(line.substr(0, line.size() - 2));
            out.append("{\n");
            out.append(indent, ' ');
            out.push_back('}');
        } else if (line.ends_with(": {},")) {
            out.append(line.substr(0, line.size() - 3));
            out.append("{\n");
            out.append(indent, ' ');
            out.append("},");
        } else {
            out.append(line);
        }
        out.push_back('\n');
        if (nl == std::string::npos) {
            break;
        }
        lineStart = nl + 1;
    }
    return out;
}

bool readBytes(const QString &path, qsizetype maximum, QByteArray *bytes, QString *error)
{
    const std::string fsPath = toStdString(path);
    const int fd = ::open(fsPath.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return reject(error, QStringLiteral("Could not open local taste profile file."));
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return reject(error, QStringLiteral("Could not open local taste profile file."));
    }
    if (st.st_size > maximum) {
        ::close(fd);
        return reject(error, QStringLiteral("Taste profile file exceeds its size limit."));
    }
    bytes->clear();
    char buf[8192];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n > 0) {
            bytes->append(buf, static_cast<qsizetype>(n));
            if (bytes->size() > maximum) {
                ::close(fd);
                return reject(error, QStringLiteral("Could not read bounded taste profile file."));
            }
            continue;
        }
        if (n == 0) break;
        if (errno == EINTR) continue;
        ::close(fd);
        return reject(error, QStringLiteral("Could not read bounded taste profile file."));
    }
    ::close(fd);
    return true;
}

bool rejectExisting(QString *error)
{
    return reject(error, QStringLiteral("Taste profile file already exists. Explicit replace is required."));
}

// The errors link(2) reports on filesystems without hard links: vfat and
// exFAT, and many FUSE and SMB mounts.
bool lacksHardLinks(int code)
{
    switch (code) {
    case EPERM:
    case EOPNOTSUPP:
    case EXDEV:
        return true;
    default:
        return code == ENOTSUP;
    }
}

bool writeAllFd(int fd, const QByteArray &bytes) noexcept
{
    qsizetype offset = 0;
    while (offset < bytes.size()) {
        const ssize_t n = ::write(fd, bytes.constData() + offset, static_cast<std::size_t>(bytes.size() - offset));
        if (n > 0) {
            offset += static_cast<qsizetype>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}

bool fsyncFd(int fd) noexcept
{
    for (;;) {
        if (::fsync(fd) == 0) return true;
        if (errno == EINTR) continue;
        return false;
    }
}

// Creating the destination exclusively never replaces an existing entry. A
// failure after creation leaves the entry in place: by then another process may
// own the name, and unlinking it could remove that process's file.
bool createExclusive(const QString &path, const QByteArray &bytes, QString *error)
{
    const std::string fsPath = toStdString(path);
    const int fd = ::open(fsPath.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        const int err = errno;
        if (err == EEXIST) {
            return rejectExisting(error);
        }
        std::error_code ec;
        const auto st = std::filesystem::symlink_status(std::filesystem::path(fsPath), ec);
        if (!ec && (std::filesystem::exists(st) || std::filesystem::is_symlink(st))) {
            return rejectExisting(error);
        }
        return reject(error, QStringLiteral("Could not write taste profile: %1.")
                                 .arg(QString::fromStdString(std::system_category().message(err))));
    }
    const bool ok = writeAllFd(fd, bytes) && fsyncFd(fd);
    const int writeErr = errno;
    const bool closed = ::close(fd) == 0;
    const int closeErr = errno;
    if (!ok || !closed) {
        return reject(error, QStringLiteral("Could not write taste profile: %1.")
                                 .arg(QString::fromStdString(std::system_category().message(!ok ? writeErr : closeErr))));
    }
    return true;
}

bool atomicWrite(const QString &path, const QByteArray &bytes, bool replace, QString *error)
{
    const std::string fsPath = toStdString(path);
    if (!replace) {
        std::string tempPath;
        int fd = -1;
        for (int attempt = 0; attempt < 32; ++attempt) {
            tempPath = fsPath + "." + muzaiten::native::randomHex(6);
            fd = ::open(tempPath.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
            if (fd >= 0) break;
            if (errno != EEXIST) break;
        }
        if (fd < 0) {
            return reject(error, QStringLiteral("Could not prepare atomic taste profile write."));
        }
        const bool ok = writeAllFd(fd, bytes) && fsyncFd(fd);
        const bool closed = ::close(fd) == 0;
        if (!ok || !closed) {
            ::unlink(tempPath.c_str());
            return reject(error, QStringLiteral("Could not prepare atomic taste profile write."));
        }
        // Linking the completed sibling file publishes atomically without
        // replacing a destination that appeared after the preview.
        const int linked = ::link(tempPath.c_str(), fsPath.c_str());
        const int code = errno;
        ::unlink(tempPath.c_str());
        if (linked == 0) {
            return true;
        }
        if (code == EEXIST) {
            return rejectExisting(error);
        }
        if (lacksHardLinks(code)) {
            return createExclusive(path, bytes, error);
        }
        return reject(error, QStringLiteral("Could not write taste profile: %1.")
                                 .arg(QString::fromStdString(std::system_category().message(code))));
    }
    const auto written = muzaiten::native::atomicWriteFile(
        std::filesystem::path(fsPath),
        std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(bytes.constData()),
                                 static_cast<std::size_t>(bytes.size())),
        0600);
    if (!written) {
        return reject(error, QStringLiteral("Could not atomically write taste profile."));
    }
    return true;
}

// Retained buckets as shares in whole hundredths. Largest-remainder rounding
// keeps each set summing to exactly 1.00; a bucket that rounds to nothing is
// dropped. Ties go to the earlier label so the result is deterministic.
QMap<QString, double> retainedShares(const QMap<QString, int> &support)
{
    qint64 total = 0;
    for (const int count : support) {
        if (count >= TasteProfiles::MinimumSupport) {
            total += count;
        }
    }
    struct Bucket {
        QString label;
        qint64 hundredths;
        qint64 remainder;
    };
    QList<Bucket> buckets;
    qint64 assigned = 0;
    for (auto it = support.begin(); it != support.end(); ++it) {
        if (it.value() >= TasteProfiles::MinimumSupport) {
            const qint64 scaled = qint64{it.value()} * 100;
            buckets.append({it.key(), scaled / total, scaled % total});
            assigned += scaled / total;
        }
    }
    std::stable_sort(buckets.begin(), buckets.end(),
                     [](const Bucket &left, const Bucket &right) { return left.remainder > right.remainder; });
    for (qsizetype i = 0; assigned < 100 && i < buckets.size(); ++i, ++assigned) {
        ++buckets[i].hundredths;
    }
    QMap<QString, double> shares;
    for (const Bucket &bucket : buckets) {
        if (bucket.hundredths > 0) {
            shares.insert(bucket.label, static_cast<double>(bucket.hundredths) / 100.0);
        }
    }
    return shares;
}

// The bounds are checked before the store file is replaced, so a refused write
// leaves the previous store intact.
bool saveSeeds(const QMap<QString, TasteProfile> &profiles, QString *error)
{
    if (profiles.size() > TasteProfiles::MaximumSeeds) {
        return reject(error, QStringLiteral("At most %1 local taste seeds can be stored.")
                                 .arg(TasteProfiles::MaximumSeeds));
    }
    Json entries = Json::array();
    for (auto it = profiles.begin(); it != profiles.end(); ++it) {
        entries.push_back(Json{
            {"name", toStdString(it.key())},
            {"profile", objectFor(it.value())},
        });
    }
    const std::string dumped = serializeIndented(Json{
        {"format", "muzaiten-taste-seeds"},
        {"version", 1},
        {"profiles", std::move(entries)},
    });
    if (static_cast<qsizetype>(dumped.size()) > TasteProfiles::MaximumStoreBytes) {
        return reject(error, QStringLiteral("Local taste seed store would exceed its size limit."));
    }
    const QByteArray bytes(dumped.data(), static_cast<qsizetype>(dumped.size()));
    return atomicWrite(TasteProfiles::storagePath(), bytes, true, error);
}

} // namespace

namespace TasteProfiles {

QString contentsDescription()
{
    return QStringLiteral("Contains canonical genre shares, tempo and energy quartiles, and optional decade shares "
                          "of the playable tracks in source directories with Library enabled. "
                          "Tracks marked \"Don't learn from this\" are left out. "
                          "Buckets supported by fewer than five distinct tracks are omitted. "
                          "Shares and energy quartiles are rounded to hundredths and tempo quartiles to whole BPM. "
                          "These aggregates reveal library taste. Suppression and quantization do not guarantee anonymity. "
                          "No artist, album or track names, recording identifiers, paths, timestamps, "
                          "raw counts, listening history, skips or ratings are included.");
}

bool validName(const QString &name)
{
    if (name.isEmpty() || name != name.trimmed() || name.size() > 100) {
        return false;
    }
    for (const QChar ch : name) {
        if (!ch.isPrint() || ch == QLatin1Char('/') || ch == QLatin1Char('\\')) {
            return false;
        }
    }
    return true;
}

bool parse(const QByteArray &bytes, TasteProfile *profile, QString *error)
{
    error->clear();
    if (bytes.size() > MaximumBytes) {
        return reject(error, QStringLiteral("Taste profile file exceeds 64 KiB."));
    }
    Json object;
    if (!document(bytes, &object, error)
        || !keys(object, {"format", "version", "genres", "features"}, {"decades"}, error)) {
        return false;
    }
    const Json *versionVal = muzaiten::native::findField(object, "version");
    if (muzaiten::native::getString(object, "format") != "muzaiten-taste-profile"
        || versionVal == nullptr || !versionVal->is_number() || versionVal->get<double>() != 1.0) {
        return reject(error, QStringLiteral("Unsupported taste profile format or version; expected v1."));
    }
    TasteProfile parsed;
    if (!shares(object.at("genres"), true, &parsed.genres, error)
        || (object.contains("decades") && !shares(object.at("decades"), false, &parsed.decades, error))) {
        return false;
    }
    const Json &features = object.at("features");
    if (!features.is_object() || !keys(features, {}, {"tempo_bpm", "energy"}, error)) {
        return reject(error, QStringLiteral("Taste features must contain only tempo_bpm and energy quartiles."));
    }
    for (auto it = features.begin(); it != features.end(); ++it) {
        if (!it.value().is_object() || !keys(it.value(), {"q25", "q50", "q75"}, {}, error)) {
            return reject(error, QStringLiteral("Taste quartiles require exactly q25, q50 and q75."));
        }
        QVector<double> values;
        const bool tempo = it.key() == "tempo_bpm";
        for (const char *key : {"q25", "q50", "q75"}) {
            const Json &entry = it.value().at(key);
            const bool isNum = entry.is_number();
            const double value = isNum ? entry.get<double>() : 0.0;
            if (!isNum || !std::isfinite(value) || value < 0.0
                || value > (tempo ? 1000.0 : 1.0) || (tempo && value == 0.0)) {
                return reject(error, QStringLiteral("Invalid taste feature quartile."));
            }
            values.append(value);
        }
        if (values[0] > values[1] || values[1] > values[2]) {
            return reject(error, QStringLiteral("Taste feature quartiles must be ordered."));
        }
        parsed.features.insert(toQString(it.key()), {values[0], values[1], values[2]});
    }
    if (parsed.genres.isEmpty() && parsed.features.isEmpty()) {
        return reject(error, QStringLiteral("Taste seed needs a supported genre or feature distribution."));
    }
    // Export and seed storage write objectFor(parsed); the bound applies to its serialization.
    if (static_cast<qsizetype>(serializeIndented(objectFor(parsed)).size()) > MaximumBytes) {
        return reject(error, QStringLiteral("Normalized taste profile exceeds 64 KiB."));
    }
    *profile = std::move(parsed);
    return true;
}

bool encode(const TasteProfile &profile, QByteArray *bytes, QString *error)
{
    for (auto it = profile.features.begin(); it != profile.features.end(); ++it) {
        if (!std::isfinite(it->q25) || !std::isfinite(it->q50) || !std::isfinite(it->q75)) {
            return reject(error, QStringLiteral("Invalid taste feature quartile."));
        }
    }
    const std::string dumped = serializeIndented(objectFor(profile));
    const QByteArray encoded(dumped.data(), static_cast<qsizetype>(dumped.size()));
    TasteProfile validated;
    if (!parse(encoded, &validated, error)) {
        return false;
    }
    *bytes = encoded;
    return true;
}

bool exceedsBound(const TasteProfile &profile)
{
    return static_cast<qsizetype>(serializeIndented(objectFor(profile)).size()) > MaximumBytes;
}

bool read(const QString &path, TasteProfile *profile, QString *error)
{
    QByteArray bytes;
    return readBytes(path, MaximumBytes, &bytes, error) && parse(bytes, profile, error);
}

bool write(const QString &path, const QByteArray &preview, bool replace, QString *error)
{
    TasteProfile validated;
    return parse(preview, &validated, error) && atomicWrite(path, preview, replace, error);
}

bool aggregate(const QVector<TrackScorer::Candidate> &tracks, bool optIn, bool includeDecades,
               TasteProfile *profile, QString *error)
{
    if (!optIn) {
        return reject(error, QStringLiteral("Taste export requires explicit opt-in on every invocation: --opt-in."));
    }
    QMap<QString, int> genreSupport;
    QMap<QString, int> decadeSupport;
    QMap<QString, QVector<double>> samples;
    QSet<QString> identities;
    QSet<qint64> contentGroups;
    for (const auto &track : tracks) {
        const QString identity = track.songKey.isEmpty() ? track.path : track.songKey;
        if (identity.isEmpty() || identities.contains(identity)
            || (track.contentGroupId >= 0 && contentGroups.contains(track.contentGroupId))) {
            continue;
        }
        identities.insert(identity);
        if (track.contentGroupId >= 0) {
            contentGroups.insert(track.contentGroupId);
        }
        const QSet<QString> genres(track.genresFolded.begin(), track.genresFolded.end());
        for (const QString &genre : genres) {
            if (genreLabel(genre)) {
                ++genreSupport[genre];
            }
        }
        if (std::isfinite(track.tempoBpm) && track.tempoBpm > 0.0 && track.tempoBpm <= 1000.0) {
            samples[QStringLiteral("tempo_bpm")].append(track.tempoBpm);
        }
        if (std::isfinite(track.energy) && track.energy >= 0.0 && track.energy <= 1.0) {
            samples[QStringLiteral("energy")].append(track.energy);
        }
        if (includeDecades && track.year >= 1000 && track.year < 3000) {
            ++decadeSupport[QString::number(track.year / 10 * 10)];
        }
    }
    TasteProfile aggregated;
    aggregated.genres = retainedShares(genreSupport);
    aggregated.decades = retainedShares(decadeSupport);
    for (auto it = samples.begin(); it != samples.end(); ++it) {
        if (it->size() < MinimumSupport) {
            continue;
        }
        std::sort(it->begin(), it->end());
        // An interpolated quartile can equal one track's exact extractor value,
        // so tempo rounds to whole BPM and energy to hundredths.
        const bool tempo = it.key() == QLatin1String("tempo_bpm");
        const auto quantile = [&values = it.value(), tempo](double fraction) {
            const double index = fraction * static_cast<double>(values.size() - 1);
            const auto lower = static_cast<qsizetype>(std::floor(index));
            const auto upper = static_cast<qsizetype>(std::ceil(index));
            const double value = values[lower] + (values[upper] - values[lower]) * (index - static_cast<double>(lower));
            return tempo ? std::clamp(std::round(value), 1.0, 1000.0) : std::round(value * 100.0) / 100.0;
        };
        aggregated.features.insert(it.key(), {quantile(0.25), quantile(0.5), quantile(0.75)});
    }
    QByteArray validated;
    if (!encode(aggregated, &validated, error)) {
        return false;
    }
    *profile = std::move(aggregated);
    return true;
}

TasteProfile withAliases(const TasteProfile &profile, const QHash<QString, QString> &aliases)
{
    TasteProfile canonical = profile;
    canonical.genres.clear();
    double retained = 0.0;
    bool dropped = false;
    std::unordered_map<std::string, std::string> nativeAliases;
    nativeAliases.reserve(static_cast<std::size_t>(aliases.size()));
    for (auto it = aliases.cbegin(); it != aliases.cend(); ++it) {
        nativeAliases.emplace(it.key().toStdString(), it.value().toStdString());
    }
    for (auto it = profile.genres.begin(); it != profile.genres.end(); ++it) {
        const QString label = QString::fromStdString(GenreTags::canonical(it.key().toStdString(), nativeAliases));
        if (genreLabel(label)) {
            canonical.genres[label] += it.value();
            retained += it.value();
        } else {
            dropped = true;
        }
    }
    if (dropped && retained > 0.0) {
        for (double &share : canonical.genres) {
            share /= retained;
        }
    }
    return canonical;
}

double similarity(const TasteProfile &profile, const TrackScorer::Candidate &candidate)
{
    double genre = 0.0;
    for (const QString &label : candidate.genresFolded) {
        genre = std::max(genre, profile.genres.value(label));
    }
    double features = 0.0;
    for (auto it = profile.features.begin(); it != profile.features.end(); ++it) {
        const bool tempo = it.key() == QLatin1String("tempo_bpm");
        const double value = tempo ? candidate.tempoBpm : candidate.energy;
        if (!std::isfinite(value) || (tempo ? value <= 0.0 || value > 1000.0 : value < 0.0 || value > 1.0)) {
            continue;
        }
        const double scale = std::max(it->q75 - it->q25, tempo ? 20.0 : 0.1);
        features += std::max(0.0, 1.0 - std::abs(value - it->q50) / scale);
    }
    if (!profile.features.isEmpty()) {
        features /= static_cast<double>(profile.features.size());
    }
    return std::clamp(2.0 * genre + features, 0.0, MaximumScore);
}

QString storagePath()
{
    const std::filesystem::path p = std::filesystem::path(AppPaths::configDir())
        / "radio-taste-seeds.json";
    return toQString(p.string());
}

bool load(QMap<QString, TasteProfile> *profiles, QString *error)
{
    error->clear();
    QMap<QString, TasteProfile> loaded;
    const QString path = storagePath();
    std::error_code ec;
    if (!std::filesystem::exists(std::filesystem::path(toStdString(path)), ec)) {
        profiles->clear();
        return true;
    }
    QByteArray bytes;
    Json object;
    if (!readBytes(path, TasteProfiles::MaximumStoreBytes, &bytes, error) || !document(bytes, &object, error)
        || !keys(object, {"format", "version", "profiles"}, {}, error)) {
        return false;
    }
    const Json *versionVal = muzaiten::native::findField(object, "version");
    const Json *profilesArr = muzaiten::native::getArray(object, "profiles");
    if (muzaiten::native::getString(object, "format") != "muzaiten-taste-seeds"
        || versionVal == nullptr || !versionVal->is_number() || versionVal->get<double>() != 1.0
        || profilesArr == nullptr
        || static_cast<int>(profilesArr->size()) > TasteProfiles::MaximumSeeds) {
        return reject(error, QStringLiteral("Invalid local taste seed store."));
    }
    for (const Json &value : *profilesArr) {
        if (!value.is_object() || !keys(value, {"name", "profile"}, {}, error)) {
            return reject(error, QStringLiteral("Invalid or duplicate local taste seed."));
        }
        const QString name = toQString(muzaiten::native::getString(value, "name"));
        const Json *profileObj = muzaiten::native::getObject(value, "profile");
        TasteProfile profile;
        const std::string dumpedProfile = profileObj != nullptr ? serializeIndented(*profileObj) : std::string{};
        if (!validName(name) || loaded.contains(name) || profileObj == nullptr
            || !parse(QByteArray(dumpedProfile.data(), static_cast<qsizetype>(dumpedProfile.size())), &profile, error)) {
            return reject(error, QStringLiteral("Invalid or duplicate local taste seed."));
        }
        loaded.insert(name, profile);
    }
    *profiles = std::move(loaded);
    return true;
}

bool importProfile(const QString &name, const TasteProfile &profile, bool replace, bool dryRun, QString *error)
{
    QByteArray bytes;
    if (!validName(name)) {
        return reject(error, QStringLiteral("Taste seed name must be 1 to 100 printable characters without slashes or surrounding whitespace."));
    }
    if (!encode(profile, &bytes, error)) {
        return false;
    }
    FeatureStoreLock::FileLock lock(storagePath() + QStringLiteral(".lock"));
    if (!dryRun && !lock.tryLock(30'000)) {
        return reject(error, QStringLiteral("Taste seed store is busy."));
    }
    QMap<QString, TasteProfile> profiles;
    if (!load(&profiles, error)) {
        return false;
    }
    if (dryRun) {
        return true;
    }
    if (profiles.contains(name) && !replace) {
        return reject(error, QStringLiteral("Taste seed already exists. Explicit replacement is required."));
    }
    profiles.insert(name, profile);
    return saveSeeds(profiles, error);
}

bool remove(const QString &name, QString *error)
{
    FeatureStoreLock::FileLock lock(storagePath() + QStringLiteral(".lock"));
    if (!lock.tryLock(30'000)) {
        return reject(error, QStringLiteral("Taste seed store is busy."));
    }
    QMap<QString, TasteProfile> profiles;
    if (!load(&profiles, error)) {
        return false;
    }
    if (!profiles.remove(name)) {
        return reject(error, QStringLiteral("Taste seed not found."));
    }
    return saveSeeds(profiles, error);
}

} // namespace TasteProfiles
