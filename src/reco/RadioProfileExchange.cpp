#include "reco/RadioProfileExchange.h"

#include "fs/FilePublish.h"
#include "native/Json.h"
#include "native/Utf8.h"

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

using muzaiten::native::Json;

bool reject(std::string *error, std::string message)
{
    if (error != nullptr) {
        *error = std::move(message);
    }
    return false;
}

bool exactKeys(const Json &object, const std::set<std::string> &keys, std::string *error)
{
    for (auto it = object.begin(); it != object.end(); ++it) {
        if (!keys.contains(it.key())) {
            return reject(error, "Unknown profile key: " + it.key() + ".");
        }
    }
    for (const std::string &key : keys) {
        if (!object.contains(key)) {
            return reject(error, "Missing profile key: " + key + ".");
        }
    }
    return true;
}

// JSON parsers silently collapse duplicate keys; exchange objects require unique keys.
bool uniqueKeys(std::string_view bytes, std::string *error)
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
                    return reject(error, "Duplicate profile key: " + key + ".");
                }
                objects.back().insert(key);
            }
        }
    }
    return true;
}

bool number(const Json &object, std::string_view key, double minimum, double maximum,
            double *value, std::string *error)
{
    const Json *entry = muzaiten::native::findField(object, key);
    if (entry == nullptr || !entry->is_number()) {
        return reject(error, "Invalid profile value: " + std::string(key) + ".");
    }
    const double parsed = entry->get<double>();
    if (!std::isfinite(parsed) || parsed < minimum || parsed > maximum) {
        return reject(error, "Invalid profile value: " + std::string(key) + ".");
    }
    *value = parsed;
    return true;
}

Json objectForProfile(const RadioProfile &profile)
{
    const std::string wBytes = TrackScorer::weightsToJson(profile.weights);
    auto wParsed = muzaiten::native::parseJson(wBytes);
    return Json{
        {"format", "muzaiten-radio-profile"},
        {"version", 1},
        {"name", profile.name},
        {"origin", RadioProfileExchange::originName(profile.origin)},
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

std::string originName(RadioProfile::Origin origin)
{
    switch (origin) {
    case RadioProfile::Origin::Manual: return "manual";
    case RadioProfile::Origin::Learned: return "learned";
    case RadioProfile::Origin::Unknown: return "unknown";
    }
    return "unknown";
}

std::string contentsDescription()
{
    return "Contains the profile name, origin, scoring weights and session decay. "
           "No paths, listening history, track or artist identifiers, timestamps or telemetry rows.";
}

bool parse(std::string_view raw, RadioProfile *profile, std::string *error)
{
    if (error != nullptr) {
        error->clear();
    }
    if (std::ssize(raw) > MaximumBytes) {
        return reject(error, "Radio profile file exceeds 64 KiB.");
    }
    if (!muzaiten::native::isValidUtf8(raw)) {
        return reject(error, "Radio profile file must be valid UTF-8.");
    }
    const auto document = muzaiten::native::parseJson(raw, static_cast<std::size_t>(MaximumBytes));
    if (!document || !document->is_object()) {
        return reject(error, "Radio profile file must be a complete JSON object.");
    }
    if (!uniqueKeys(raw, error)) {
        return false;
    }
    const Json &object = *document;
    if (!exactKeys(object, {"format", "version", "name", "origin", "weights", "sessionDecay"}, error)) {
        return false;
    }
    if (muzaiten::native::getString(object, "format") != "muzaiten-radio-profile") {
        return reject(error, "Unknown radio profile format.");
    }
    const Json *version = muzaiten::native::findField(object, "version");
    if (version == nullptr || !version->is_number() || version->get<double>() != 1.0) {
        return reject(error, "Unsupported radio profile version; expected 1.");
    }
    RadioProfile parsed;
    const Json *nameVal = muzaiten::native::findField(object, "name");
    parsed.name = (nameVal && nameVal->is_string()) ? nameVal->get<std::string>() : std::string{};
    if (nameVal == nullptr || !nameVal->is_string() || parsed.name.empty()
        || parsed.name != muzaiten::native::trimUnicode(parsed.name)
        || static_cast<std::ptrdiff_t>(muzaiten::native::countUtf8CodePoints(parsed.name)) > MaximumNameLength) {
        return reject(error, "Profile name must be 1 to 200 characters without surrounding whitespace.");
    }
    if (!muzaiten::native::isValidUtf8(parsed.name)) {
        return reject(error, "Profile name contains an invalid character.");
    }
    std::size_t pos = 0;
    while (pos < parsed.name.size()) {
        char32_t codePoint = 0;
        pos += muzaiten::native::decodeUtf8(parsed.name, pos, codePoint);
        if (muzaiten::native::isUnicodeControlOrFormat(codePoint)) {
            return reject(error, "Profile name contains an invalid character.");
        }
    }
    const std::string origin = muzaiten::native::getString(object, "origin");
    if (origin == "manual") {
        parsed.origin = RadioProfile::Origin::Manual;
    } else if (origin == "learned") {
        parsed.origin = RadioProfile::Origin::Learned;
    } else {
        return reject(error, "Profile origin must be manual or learned.");
    }
    const Json *weights = muzaiten::native::getObject(object, "weights");
    std::set<std::string> weightKeys;
    for (const TrackScorer::WeightSpec &spec : TrackScorer::weightSpecs()) {
        weightKeys.insert(spec.key);
    }
    if (weights == nullptr || !exactKeys(*weights, weightKeys, error)) {
        if (error != nullptr && error->empty()) {
            *error = "Profile weights must be an object.";
        }
        return false;
    }
    const std::string dumpedWeights = muzaiten::native::dumpJson(*weights);
    parsed.weights = TrackScorer::weightsFromJson(dumpedWeights, error);
    if (error != nullptr && !error->empty()) {
        return false;
    }
    const Json *decay = muzaiten::native::getObject(object, "sessionDecay");
    if (decay == nullptr || !exactKeys(*decay, {"decayStartTrack", "decayCurve", "noveltyDecayFloor", "ratingDecayFloor"}, error)) {
        if (error != nullptr && error->empty()) {
            *error = "Profile session decay must be an object.";
        }
        return false;
    }
    double start = 0.0;
    if (!number(*decay, "decayStartTrack", 1.0, 1000.0, &start, error)
        || std::floor(start) != start) {
        return reject(error, "decayStartTrack must be an integer from 1 to 1000.");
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

bool encode(const RadioProfile &profile, bool allowLearned, std::string *bytes, std::string *error)
{
    if (error != nullptr) {
        error->clear();
    }
    if (profile.origin != RadioProfile::Origin::Manual && !allowLearned) {
        return reject(error, "Learned or unknown-origin profiles can reveal listening taste. "
                             "Export requires explicit consent (CLI: --allow-learned).");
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
            return reject(error, "Invalid profile value: " + spec.key + ".");
        }
    }
    const std::string encoded = muzaiten::native::dumpJson(objectForProfile(exported), 4) + "\n";
    RadioProfile validated;
    if (!parse(encoded, &validated, error)) {
        return false;
    }
    *bytes = encoded;
    return true;
}

bool read(const std::string &path, RadioProfile *profile, std::string *error)
{
    if (error != nullptr) {
        error->clear();
    }
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return reject(error, "Could not open radio profile file.");
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return reject(error, "Could not open radio profile file.");
    }
    if (st.st_size > MaximumBytes) {
        ::close(fd);
        return reject(error, "Radio profile file exceeds 64 KiB.");
    }
    std::string bytes;
    char buf[8192];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n > 0) {
            bytes.append(buf, static_cast<std::size_t>(n));
            if (std::ssize(bytes) > MaximumBytes) {
                ::close(fd);
                return reject(error, "Radio profile file exceeds 64 KiB.");
            }
            continue;
        }
        if (n == 0) break;
        if (errno == EINTR) continue;
        ::close(fd);
        return reject(error, "Could not read radio profile file.");
    }
    ::close(fd);
    return parse(bytes, profile, error);
}

bool write(const std::string &path, const RadioProfile &profile, bool allowLearned, bool replace, std::string *error)
{
    std::string bytes;
    if (!encode(profile, allowLearned, &bytes, error)) {
        return false;
    }
    std::error_code ec;
    const auto st = std::filesystem::symlink_status(std::filesystem::path(path), ec);
    const bool existsOrLink = !ec && (std::filesystem::exists(st) || std::filesystem::is_symlink(st));
    if (!replace && existsOrLink) {
        return reject(error, "Export file already exists. Explicit replace is required.");
    }
    // Renaming over a link would leave a file in its place and the linked file
    // unchanged, so replacement is limited to a regular file.
    if (existsOrLink && !std::filesystem::is_regular_file(st)) {
        return reject(error, "Export needs a regular file destination. Links are not replaced.");
    }
    const FilePublish::Outcome outcome = FilePublish::publish(
        path,
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size()),
        replace);
    if (outcome == FilePublish::Outcome::Exists) {
        return reject(error, "Export file already exists. Explicit replace is required.");
    }
    if (outcome == FilePublish::Outcome::Failed) {
        return reject(error, "Could not atomically write radio profile file.");
    }
    return true;
}

} // namespace RadioProfileExchange
