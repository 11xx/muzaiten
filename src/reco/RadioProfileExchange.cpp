#include "reco/RadioProfileExchange.h"

#include "fs/FilePublish.h"
#include "native/Json.h"
#include "native/Utf8.h"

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

bool exactKeys(const Json &object, const std::set<std::string> &keys, QString *error)
{
    for (auto it = object.begin(); it != object.end(); ++it) {
        if (!keys.contains(it.key())) {
            return reject(error, QStringLiteral("Unknown profile key: %1.").arg(toQString(it.key())));
        }
    }
    for (const std::string &key : keys) {
        if (!object.contains(key)) {
            return reject(error, QStringLiteral("Missing profile key: %1.").arg(toQString(key)));
        }
    }
    return true;
}

// JSON parsers silently collapse duplicate keys; exchange objects require unique keys.
bool uniqueKeys(std::string_view bytes, QString *error)
{
    std::vector<std::set<std::string>> objects;
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        const char ch = bytes[i];
        if (ch == '{') {
            objects.emplace_back();
        } else if (ch == '}') {
            if (!objects.empty()) objects.pop_back();
        } else if (ch == '"') {
            const std::size_t start = i++;
            while (i < bytes.size() && bytes[i] != '"') {
                if (bytes[i] == '\\') {
                    ++i;
                }
                ++i;
            }
            std::size_t next = i + 1;
            while (next < bytes.size() && (bytes[next] == ' ' || bytes[next] == '\t'
                                           || bytes[next] == '\r' || bytes[next] == '\n')) {
                ++next;
            }
            if (next < bytes.size() && bytes[next] == ':' && !objects.empty()) {
                auto parsedKey = muzaiten::native::parseJson(bytes.substr(start, i - start + 1));
                const std::string key = (parsedKey && parsedKey->is_string()) ? parsedKey->get<std::string>() : std::string{};
                if (objects.back().contains(key)) {
                    return reject(error, QStringLiteral("Duplicate profile key: %1.").arg(toQString(key)));
                }
                objects.back().insert(key);
            }
        }
    }
    return true;
}

bool number(const Json &object, std::string_view key, double minimum, double maximum,
            double *value, QString *error)
{
    const Json *entry = muzaiten::native::findField(object, key);
    if (entry == nullptr || !entry->is_number()) {
        return reject(error, QStringLiteral("Invalid profile value: %1.").arg(toQString(key)));
    }
    const double parsed = entry->get<double>();
    if (!std::isfinite(parsed) || parsed < minimum || parsed > maximum) {
        return reject(error, QStringLiteral("Invalid profile value: %1.").arg(toQString(key)));
    }
    *value = parsed;
    return true;
}

Json objectForProfile(const RadioProfile &profile)
{
    const QByteArray wBytes = TrackScorer::weightsToJson(profile.weights);
    auto wParsed = muzaiten::native::parseJson(
        std::string_view(wBytes.constData(), static_cast<std::size_t>(wBytes.size())));
    return Json{
        {"format", "muzaiten-radio-profile"},
        {"version", 1},
        {"name", toStdString(profile.name)},
        {"origin", toStdString(RadioProfileExchange::originName(profile.origin))},
        {"weights", (wParsed && wParsed->is_object()) ? std::move(*wParsed) : Json::object()},
        {"sessionDecay", Json{
            {"decayStartTrack", profile.sessionDecay.decayStartTrack},
            {"decayCurve", profile.sessionDecay.decayCurve},
            {"noveltyDecayFloor", profile.sessionDecay.noveltyDecayFloor},
            {"ratingDecayFloor", profile.sessionDecay.ratingDecayFloor},
        }},
    };
}

} // namespace

namespace RadioProfileExchange {

QString originName(RadioProfile::Origin origin)
{
    switch (origin) {
    case RadioProfile::Origin::Manual: return QStringLiteral("manual");
    case RadioProfile::Origin::Learned: return QStringLiteral("learned");
    case RadioProfile::Origin::Unknown: return QStringLiteral("unknown");
    }
    return QStringLiteral("unknown");
}

QString contentsDescription()
{
    return QStringLiteral("Contains the profile name, origin, scoring weights and session decay. "
                          "No paths, listening history, track or artist identifiers, timestamps or telemetry rows.");
}

bool parse(const QByteArray &bytes, RadioProfile *profile, QString *error)
{
    error->clear();
    if (bytes.size() > MaximumBytes) {
        return reject(error, QStringLiteral("Radio profile file exceeds 64 KiB."));
    }
    const std::string_view raw(bytes.constData(), static_cast<std::size_t>(bytes.size()));
    if (!muzaiten::native::isValidUtf8(raw)) {
        return reject(error, QStringLiteral("Radio profile file must be valid UTF-8."));
    }
    const auto document = muzaiten::native::parseJson(raw, static_cast<std::size_t>(MaximumBytes));
    if (!document || !document->is_object()) {
        return reject(error, QStringLiteral("Radio profile file must be a complete JSON object."));
    }
    if (!uniqueKeys(raw, error)) {
        return false;
    }
    const Json &object = *document;
    if (!exactKeys(object, {"format", "version", "name", "origin", "weights", "sessionDecay"}, error)) {
        return false;
    }
    if (muzaiten::native::getString(object, "format") != "muzaiten-radio-profile") {
        return reject(error, QStringLiteral("Unknown radio profile format."));
    }
    const Json *version = muzaiten::native::findField(object, "version");
    if (version == nullptr || !version->is_number() || version->get<double>() != 1.0) {
        return reject(error, QStringLiteral("Unsupported radio profile version; expected 1."));
    }
    RadioProfile parsed;
    const Json *nameVal = muzaiten::native::findField(object, "name");
    parsed.name = (nameVal && nameVal->is_string()) ? toQString(nameVal->get<std::string>()) : QString{};
    if (nameVal == nullptr || !nameVal->is_string() || parsed.name.isEmpty() || parsed.name != parsed.name.trimmed()
        || parsed.name.size() > MaximumNameLength) {
        return reject(error, QStringLiteral("Profile name must be 1 to 200 characters without surrounding whitespace."));
    }
    for (qsizetype i = 0; i < parsed.name.size(); ++i) {
        const QChar ch = parsed.name.at(i);
        char32_t codePoint = ch.unicode();
        if (ch.isHighSurrogate()) {
            if (i + 1 >= parsed.name.size() || !parsed.name.at(i + 1).isLowSurrogate()) {
                return reject(error, QStringLiteral("Profile name contains an invalid character."));
            }
            codePoint = QChar::surrogateToUcs4(ch, parsed.name.at(++i));
        } else if (ch.isLowSurrogate()) {
            return reject(error, QStringLiteral("Profile name contains an invalid character."));
        }
        const QChar::Category category = QChar::category(codePoint);
        if (category == QChar::Other_Control || category == QChar::Other_Format) {
            return reject(error, QStringLiteral("Profile name contains an invalid character."));
        }
    }
    const std::string origin = muzaiten::native::getString(object, "origin");
    if (origin == "manual") {
        parsed.origin = RadioProfile::Origin::Manual;
    } else if (origin == "learned") {
        parsed.origin = RadioProfile::Origin::Learned;
    } else {
        return reject(error, QStringLiteral("Profile origin must be manual or learned."));
    }
    const Json *weights = muzaiten::native::getObject(object, "weights");
    std::set<std::string> weightKeys;
    for (const TrackScorer::WeightSpec &spec : TrackScorer::weightSpecs()) {
        weightKeys.insert(toStdString(spec.key));
    }
    if (weights == nullptr || !exactKeys(*weights, weightKeys, error)) {
        if (error->isEmpty()) {
            *error = QStringLiteral("Profile weights must be an object.");
        }
        return false;
    }
    const std::string dumpedWeights = muzaiten::native::dumpJson(*weights);
    parsed.weights = TrackScorer::weightsFromJson(
        QByteArray(dumpedWeights.data(), static_cast<qsizetype>(dumpedWeights.size())), error);
    if (!error->isEmpty()) {
        return false;
    }
    const Json *decay = muzaiten::native::getObject(object, "sessionDecay");
    if (decay == nullptr || !exactKeys(*decay, {"decayStartTrack", "decayCurve", "noveltyDecayFloor", "ratingDecayFloor"}, error)) {
        if (error->isEmpty()) {
            *error = QStringLiteral("Profile session decay must be an object.");
        }
        return false;
    }
    double start = 0.0;
    if (!number(*decay, "decayStartTrack", 1.0, 1000.0, &start, error)
        || std::floor(start) != start) {
        return reject(error, QStringLiteral("decayStartTrack must be an integer from 1 to 1000."));
    }
    parsed.sessionDecay.decayStartTrack = static_cast<int>(start);
    if (!number(*decay, "decayCurve", 0.0, 1.0, &parsed.sessionDecay.decayCurve, error)
        || !number(*decay, "noveltyDecayFloor", 0.0, 1.0, &parsed.sessionDecay.noveltyDecayFloor, error)
        || !number(*decay, "ratingDecayFloor", 0.0, 1.0, &parsed.sessionDecay.ratingDecayFloor, error)) {
        return false;
    }
    *profile = std::move(parsed);
    return true;
}

bool encode(const RadioProfile &profile, bool allowLearned, QByteArray *bytes, QString *error)
{
    error->clear();
    if (profile.origin != RadioProfile::Origin::Manual && !allowLearned) {
        return reject(error, QStringLiteral("Learned or unknown-origin profiles can reveal listening taste. "
                                           "Export requires explicit consent (CLI: --allow-learned)."));
    }
    RadioProfile exported = profile;
    if (exported.origin == RadioProfile::Origin::Unknown) {
        exported.origin = RadioProfile::Origin::Learned;
    }
    // Validate before JSON serialization can turn non-finite numbers into null.
    for (const TrackScorer::WeightSpec &spec : TrackScorer::weightSpecs()) {
        double value = 0.0;
        TrackScorer::weightValue(exported.weights, spec.key, &value);
        if (!std::isfinite(value)) {
            return reject(error, QStringLiteral("Invalid profile value: %1.").arg(spec.key));
        }
    }
    const std::string dumped = muzaiten::native::dumpJson(objectForProfile(exported), 4) + "\n";
    const QByteArray encoded(dumped.data(), static_cast<qsizetype>(dumped.size()));
    RadioProfile validated;
    if (!parse(encoded, &validated, error)) {
        return false;
    }
    *bytes = encoded;
    return true;
}

bool read(const QString &path, RadioProfile *profile, QString *error)
{
    error->clear();
    const std::string fsPath = toStdString(path);
    const int fd = ::open(fsPath.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return reject(error, QStringLiteral("Could not open radio profile file."));
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return reject(error, QStringLiteral("Could not open radio profile file."));
    }
    if (st.st_size > MaximumBytes) {
        ::close(fd);
        return reject(error, QStringLiteral("Radio profile file exceeds 64 KiB."));
    }
    QByteArray bytes;
    char buf[8192];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n > 0) {
            bytes.append(buf, static_cast<qsizetype>(n));
            if (bytes.size() > MaximumBytes) {
                ::close(fd);
                return reject(error, QStringLiteral("Radio profile file exceeds 64 KiB."));
            }
            continue;
        }
        if (n == 0) break;
        if (errno == EINTR) continue;
        ::close(fd);
        return reject(error, QStringLiteral("Could not read radio profile file."));
    }
    ::close(fd);
    return parse(bytes, profile, error);
}

bool write(const QString &path, const RadioProfile &profile, bool allowLearned, bool replace, QString *error)
{
    QByteArray bytes;
    if (!encode(profile, allowLearned, &bytes, error)) {
        return false;
    }
    std::error_code ec;
    const auto st = std::filesystem::symlink_status(std::filesystem::path(toStdString(path)), ec);
    const bool existsOrLink = !ec && (std::filesystem::exists(st) || std::filesystem::is_symlink(st));
    if (!replace && existsOrLink) {
        return reject(error, QStringLiteral("Export file already exists. Explicit replace is required."));
    }
    const FilePublish::Outcome outcome = FilePublish::publish(
        toStdString(path),
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(bytes.constData()),
                                      static_cast<std::size_t>(bytes.size())),
        replace);
    if (outcome == FilePublish::Outcome::Exists) {
        return reject(error, QStringLiteral("Export file already exists. Explicit replace is required."));
    }
    if (outcome == FilePublish::Outcome::Failed) {
        return reject(error, QStringLiteral("Could not atomically write radio profile file."));
    }
    return true;
}

} // namespace RadioProfileExchange
