#include "reco/TasteProfile.h"

#include "app/AppPaths.h"
#include "core/GenreTags.h"
#include "features/FeatureStoreLock.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Utf8.h"
#include "reco/TrackScorer.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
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

bool keys(const Json &object, const std::set<std::string> &required,
          const std::set<std::string> &optional, std::string *error)
{
    for (auto it = object.begin(); it != object.end(); ++it) {
        if (!required.contains(it.key()) && !optional.contains(it.key())) {
            return reject(error, "Unknown taste profile key: " + it.key() + ".");
        }
    }
    for (const std::string &key : required) {
        if (!object.contains(key)) {
            return reject(error, "Missing taste profile key: " + key + ".");
        }
    }
    return true;
}

bool document(std::string_view raw, Json *object, std::string *error)
{
    if (!muzaiten::native::isValidUtf8(raw)) {
        return reject(error, "Taste profile must be a complete UTF-8 JSON object.");
    }
    auto parsed = muzaiten::native::parseJson(raw, static_cast<std::size_t>(TasteProfiles::MaximumStoreBytes));
    if (!parsed || !parsed->is_object()) {
        return reject(error, "Taste profile must be a complete UTF-8 JSON object.");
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
                    return reject(error, "Duplicate taste profile key: " + key + ".");
                }
                stack.back().insert(key);
            }
        }
    }
    *object = std::move(*parsed);
    return true;
}

bool genreLabel(const std::string &label)
{
    if (label.empty() || muzaiten::native::countUtf8CodePoints(label) > 100
        || label != GenreTags::folded(label) || GenreTags::isNonGenre(label)) {
        return false;
    }
    // Letters, numbers and combining marks (Thai, Indic and decomposed
    // accents), plus the punctuation common genre names carry.
    constexpr std::u32string_view punctuation = U" -&'\u2019.()";
    std::size_t pos = 0;
    while (pos < label.size()) {
        char32_t cp = 0;
        pos += muzaiten::native::decodeUtf8(label, pos, cp);
        if (!muzaiten::native::isUnicodeLetterOrNumber(cp)
            && !muzaiten::native::isUnicodeNonSpacingMark(cp)
            && !muzaiten::native::isUnicodeSpacingCombiningMark(cp)
            && punctuation.find(cp) == std::u32string_view::npos) {
            return false;
        }
    }
    return true;
}

bool parseIntStrict(std::string_view text, int &out) noexcept
{
    if (text.empty()) {
        return false;
    }
    const char *begin = text.data();
    const char *end = begin + text.size();
    const auto [ptr, ec] = std::from_chars(begin, end, out);
    return ec == std::errc{} && ptr == end;
}

bool shares(const Json &value, bool genres, std::map<std::string, double> *result, std::string *error)
{
    if (!value.is_object() || value.size() > 256) {
        return reject(error, "Taste shares must be an object with at most 256 buckets.");
    }
    double total = 0.0;
    for (auto it = value.begin(); it != value.end(); ++it) {
        const std::string &label = it.key();
        bool valid = genreLabel(label);
        if (!genres) {
            int decade = 0;
            const bool ok = parseIntStrict(label, decade);
            valid = ok && decade >= 1000 && decade <= 2990 && decade % 10 == 0
                && label == std::to_string(decade);
        }
        const bool isNum = it.value().is_number();
        const double share = isNum ? it.value().get<double>() : 0.0;
        if (!valid || !isNum || !std::isfinite(share) || share <= 0.0 || share > 1.0) {
            return reject(error, "Invalid taste share bucket.");
        }
        total += share;
        (*result)[label] = share;
    }
    if (!value.empty() && std::abs(total - 1.0) > 0.000001) {
        return reject(error, "Taste shares must sum to 1.");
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
    for (const auto &[k, v] : profile.genres) {
        genres[k] = jsonNumber(v);
    }
    Json features = Json::object();
    for (const auto &[k, q] : profile.features) {
        features[k] = Json{
            {"q25", jsonNumber(q.q25)},
            {"q50", jsonNumber(q.q50)},
            {"q75", jsonNumber(q.q75)},
        };
    }
    Json object{
        {"format", "muzaiten-taste-profile"},
        {"version", 1},
        {"genres", std::move(genres)},
        {"features", std::move(features)},
    };
    if (!profile.decades.empty()) {
        Json decades = Json::object();
        for (const auto &[k, v] : profile.decades) {
            decades[k] = jsonNumber(v);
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

bool readBytes(const std::string &path, std::ptrdiff_t maximum, std::string *bytes, std::string *error)
{
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return reject(error, "Could not open local taste profile file.");
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return reject(error, "Could not open local taste profile file.");
    }
    if (st.st_size > maximum) {
        ::close(fd);
        return reject(error, "Taste profile file exceeds its size limit.");
    }
    bytes->clear();
    char buf[8192];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n > 0) {
            bytes->append(buf, static_cast<std::size_t>(n));
            if (std::ssize(*bytes) > maximum) {
                ::close(fd);
                return reject(error, "Could not read bounded taste profile file.");
            }
            continue;
        }
        if (n == 0) break;
        if (errno == EINTR) continue;
        ::close(fd);
        return reject(error, "Could not read bounded taste profile file.");
    }
    ::close(fd);
    return true;
}

bool rejectExisting(std::string *error)
{
    return reject(error, "Taste profile file already exists. Explicit replace is required.");
}

// The errors link(2) reports on filesystems without hard links: vfat and
// exFAT, and many FUSE and SMB mounts. A FUSE filesystem that does not
// implement link reports ENOSYS on kernels that pass its answer through.
bool lacksHardLinks(int code)
{
    switch (code) {
    case EPERM:
    case EOPNOTSUPP:
    case EXDEV:
    case ENOSYS:
        return true;
    default:
        return code == ENOTSUP;
    }
}

bool writeAllFd(int fd, std::string_view bytes) noexcept
{
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const ssize_t n = ::write(fd, bytes.data() + offset, bytes.size() - offset);
        if (n > 0) {
            offset += static_cast<std::size_t>(n);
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
bool createExclusive(const std::string &path, std::string_view bytes, std::string *error)
{
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        const int err = errno;
        if (err == EEXIST) {
            return rejectExisting(error);
        }
        std::error_code ec;
        const auto st = std::filesystem::symlink_status(std::filesystem::path(path), ec);
        if (!ec && (std::filesystem::exists(st) || std::filesystem::is_symlink(st))) {
            return rejectExisting(error);
        }
        return reject(error, "Could not write taste profile: " + std::system_category().message(err) + ".");
    }
    const bool ok = writeAllFd(fd, bytes) && fsyncFd(fd);
    const int writeErr = errno;
    const bool closed = ::close(fd) == 0;
    const int closeErr = errno;
    if (!ok || !closed) {
        return reject(error, "Could not write taste profile: "
                             + std::system_category().message(!ok ? writeErr : closeErr) + ".");
    }
    return true;
}

bool atomicWrite(const std::string &path, std::string_view bytes, bool replace, std::string *error)
{
    if (!replace) {
        std::string tempPath;
        int fd = -1;
        for (int attempt = 0; attempt < 32; ++attempt) {
            tempPath = path + "." + muzaiten::native::randomHex(6);
            fd = ::open(tempPath.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
            if (fd >= 0) break;
            if (errno != EEXIST) break;
        }
        if (fd < 0) {
            return reject(error, "Could not prepare atomic taste profile write.");
        }
        const bool ok = writeAllFd(fd, bytes) && fsyncFd(fd);
        const bool closed = ::close(fd) == 0;
        if (!ok || !closed) {
            ::unlink(tempPath.c_str());
            return reject(error, "Could not prepare atomic taste profile write.");
        }
        // Linking the completed sibling file publishes atomically without
        // replacing a destination that appeared after the preview.
        const int linked = ::link(tempPath.c_str(), path.c_str());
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
        return reject(error, "Could not write taste profile: " + std::system_category().message(code) + ".");
    }
    const auto written = muzaiten::native::atomicWriteFile(
        std::filesystem::path(path),
        std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()),
        0600);
    if (!written) {
        return reject(error, "Could not atomically write taste profile.");
    }
    return true;
}

// Retained buckets as shares in whole hundredths. Largest-remainder rounding
// keeps each set summing to exactly 1.00; a bucket that rounds to nothing is
// dropped. Ties go to the earlier label so the result is deterministic.
std::map<std::string, double> retainedShares(const std::map<std::string, int> &support)
{
    std::int64_t total = 0;
    for (const auto &[label, count] : support) {
        if (count >= TasteProfiles::MinimumSupport) {
            total += count;
        }
    }
    struct Bucket {
        std::string label;
        std::int64_t hundredths;
        std::int64_t remainder;
    };
    std::vector<Bucket> buckets;
    std::int64_t assigned = 0;
    for (const auto &[label, count] : support) {
        if (count >= TasteProfiles::MinimumSupport) {
            const std::int64_t scaled = std::int64_t{count} * 100;
            buckets.push_back({label, scaled / total, scaled % total});
            assigned += scaled / total;
        }
    }
    std::stable_sort(buckets.begin(), buckets.end(),
                     [](const Bucket &left, const Bucket &right) { return left.remainder > right.remainder; });
    for (std::size_t i = 0; assigned < 100 && i < buckets.size(); ++i, ++assigned) {
        ++buckets[i].hundredths;
    }
    std::map<std::string, double> out;
    for (const Bucket &bucket : buckets) {
        if (bucket.hundredths > 0) {
            out[bucket.label] = static_cast<double>(bucket.hundredths) / 100.0;
        }
    }
    return out;
}

// The bounds are checked before the store file is replaced, so a refused write
// leaves the previous store intact.
bool saveSeeds(const std::map<std::string, TasteProfile> &profiles, std::string *error)
{
    if (std::ssize(profiles) > TasteProfiles::MaximumSeeds) {
        return reject(error, "At most " + std::to_string(TasteProfiles::MaximumSeeds)
                             + " local taste seeds can be stored.");
    }
    Json entries = Json::array();
    for (const auto &[name, prof] : profiles) {
        entries.push_back(Json{
            {"name", name},
            {"profile", objectFor(prof)},
        });
    }
    const std::string dumped = serializeIndented(Json{
        {"format", "muzaiten-taste-seeds"},
        {"version", 1},
        {"profiles", std::move(entries)},
    });
    if (std::ssize(dumped) > TasteProfiles::MaximumStoreBytes) {
        return reject(error, "Local taste seed store would exceed its size limit.");
    }
    return atomicWrite(TasteProfiles::storagePath(), dumped, true, error);
}

} // namespace

namespace TasteProfiles {

std::string contentsDescription()
{
    return "Contains canonical genre shares, tempo and energy quartiles, and optional decade shares "
           "of the playable tracks in source directories with Library enabled. "
           "Tracks marked \"Don't learn from this\" are left out. "
           "Buckets supported by fewer than five distinct tracks are omitted. "
           "Shares and energy quartiles are rounded to hundredths and tempo quartiles to whole BPM. "
           "These aggregates reveal library taste. Suppression and quantization do not guarantee anonymity. "
           "No artist, album or track names, recording identifiers, paths, timestamps, "
           "raw counts, listening history, skips or ratings are included.";
}

bool validName(const std::string &name)
{
    if (name.empty() || name != muzaiten::native::trimUnicode(name)
        || muzaiten::native::countUtf8CodePoints(name) > 100) {
        return false;
    }
    std::size_t pos = 0;
    while (pos < name.size()) {
        char32_t cp = 0;
        pos += muzaiten::native::decodeUtf8(name, pos, cp);
        if (!muzaiten::native::isUnicodePrintable(cp) || cp == U'/' || cp == U'\\') {
            return false;
        }
    }
    return true;
}

bool parse(std::string_view bytes, TasteProfile *profile, std::string *error)
{
    if (error != nullptr) {
        error->clear();
    }
    if (std::ssize(bytes) > MaximumBytes) {
        return reject(error, "Taste profile file exceeds 64 KiB.");
    }
    Json object;
    if (!document(bytes, &object, error)
        || !keys(object, {"format", "version", "genres", "features"}, {"decades"}, error)) {
        return false;
    }
    const Json *versionVal = muzaiten::native::findField(object, "version");
    if (muzaiten::native::getString(object, "format") != "muzaiten-taste-profile"
        || versionVal == nullptr || !versionVal->is_number() || versionVal->get<double>() != 1.0) {
        return reject(error, "Unsupported taste profile format or version; expected v1.");
    }
    TasteProfile parsed;
    if (!shares(object.at("genres"), true, &parsed.genres, error)
        || (object.contains("decades") && !shares(object.at("decades"), false, &parsed.decades, error))) {
        return false;
    }
    const Json &features = object.at("features");
    if (!features.is_object() || !keys(features, {}, {"tempo_bpm", "energy"}, error)) {
        return reject(error, "Taste features must contain only tempo_bpm and energy quartiles.");
    }
    for (auto it = features.begin(); it != features.end(); ++it) {
        if (!it.value().is_object() || !keys(it.value(), {"q25", "q50", "q75"}, {}, error)) {
            return reject(error, "Taste quartiles require exactly q25, q50 and q75.");
        }
        std::vector<double> values;
        const bool tempo = it.key() == "tempo_bpm";
        for (const char *key : {"q25", "q50", "q75"}) {
            const Json &entry = it.value().at(key);
            const bool isNum = entry.is_number();
            const double value = isNum ? entry.get<double>() : 0.0;
            if (!isNum || !std::isfinite(value) || value < 0.0
                || value > (tempo ? 1000.0 : 1.0) || (tempo && value == 0.0)) {
                return reject(error, "Invalid taste feature quartile.");
            }
            values.push_back(value);
        }
        if (values[0] > values[1] || values[1] > values[2]) {
            return reject(error, "Taste feature quartiles must be ordered.");
        }
        parsed.features[it.key()] = {values[0], values[1], values[2]};
    }
    if (parsed.genres.empty() && parsed.features.empty()) {
        return reject(error, "Taste seed needs a supported genre or feature distribution.");
    }
    // Export and seed storage write objectFor(parsed); the bound applies to its serialization.
    if (std::ssize(serializeIndented(objectFor(parsed))) > MaximumBytes) {
        return reject(error, "Normalized taste profile exceeds 64 KiB.");
    }
    *profile = std::move(parsed);
    return true;
}

bool encode(const TasteProfile &profile, std::string *bytes, std::string *error)
{
    for (const auto &[k, q] : profile.features) {
        if (!std::isfinite(q.q25) || !std::isfinite(q.q50) || !std::isfinite(q.q75)) {
            return reject(error, "Invalid taste feature quartile.");
        }
    }
    const std::string dumped = serializeIndented(objectFor(profile));
    TasteProfile validated;
    if (!parse(dumped, &validated, error)) {
        return false;
    }
    *bytes = dumped;
    return true;
}

bool exceedsBound(const TasteProfile &profile)
{
    return std::ssize(serializeIndented(objectFor(profile))) > MaximumBytes;
}

bool read(const std::string &path, TasteProfile *profile, std::string *error)
{
    std::string bytes;
    return readBytes(path, MaximumBytes, &bytes, error) && parse(bytes, profile, error);
}

bool write(const std::string &path, std::string_view preview, bool replace, std::string *error)
{
    TasteProfile validated;
    if (!parse(preview, &validated, error)) {
        return false;
    }
    // Renaming over a link would leave a file in its place and the linked file
    // unchanged, so replacement is limited to a regular file.
    std::error_code ec;
    const auto st = std::filesystem::symlink_status(std::filesystem::path(path), ec);
    const bool occupied = !ec && std::filesystem::exists(st);
    if (replace && occupied && !std::filesystem::is_regular_file(st)) {
        return reject(error, "Export needs a regular file destination. Links are not replaced.");
    }
    return atomicWrite(path, preview, replace, error);
}

bool aggregate(const std::vector<TrackScorer::Candidate> &tracks, bool optIn, bool includeDecades,
               TasteProfile *profile, std::string *error)
{
    if (!optIn) {
        return reject(error, "Taste export requires explicit opt-in on every invocation: --opt-in.");
    }
    std::map<std::string, int> genreSupport;
    std::map<std::string, int> decadeSupport;
    std::map<std::string, std::vector<double>> samples;
    std::unordered_set<std::string> identities;
    std::unordered_set<std::int64_t> contentGroups;
    for (const auto &track : tracks) {
        const std::string &identity = track.songKey.empty() ? track.path : track.songKey;
        if (identity.empty() || identities.contains(identity)
            || (track.contentGroupId >= 0 && contentGroups.contains(track.contentGroupId))) {
            continue;
        }
        identities.insert(identity);
        if (track.contentGroupId >= 0) {
            contentGroups.insert(track.contentGroupId);
        }
        const std::unordered_set<std::string> genres(track.genresFolded.begin(), track.genresFolded.end());
        for (const std::string &genre : genres) {
            if (genreLabel(genre)) {
                ++genreSupport[genre];
            }
        }
        if (std::isfinite(track.tempoBpm) && track.tempoBpm > 0.0 && track.tempoBpm <= 1000.0) {
            samples["tempo_bpm"].push_back(track.tempoBpm);
        }
        if (std::isfinite(track.energy) && track.energy >= 0.0 && track.energy <= 1.0) {
            samples["energy"].push_back(track.energy);
        }
        if (includeDecades && track.year >= 1000 && track.year < 3000) {
            ++decadeSupport[std::to_string(track.year / 10 * 10)];
        }
    }
    TasteProfile aggregated;
    aggregated.genres = retainedShares(genreSupport);
    aggregated.decades = retainedShares(decadeSupport);
    for (auto &[key, values] : samples) {
        if (std::ssize(values) < MinimumSupport) {
            continue;
        }
        std::sort(values.begin(), values.end());
        // An interpolated quartile can equal one track's exact extractor value,
        // so tempo rounds to whole BPM and energy to hundredths.
        const bool tempo = key == "tempo_bpm";
        const auto quantile = [&values, tempo](double fraction) {
            const double index = fraction * static_cast<double>(values.size() - 1);
            const auto lower = static_cast<std::size_t>(std::floor(index));
            const auto upper = static_cast<std::size_t>(std::ceil(index));
            const double value = values[lower] + (values[upper] - values[lower]) * (index - static_cast<double>(lower));
            return tempo ? std::clamp(std::round(value), 1.0, 1000.0) : std::round(value * 100.0) / 100.0;
        };
        aggregated.features[key] = {quantile(0.25), quantile(0.5), quantile(0.75)};
    }
    std::string validated;
    if (!encode(aggregated, &validated, error)) {
        return false;
    }
    *profile = std::move(aggregated);
    return true;
}

TasteProfile withAliases(const TasteProfile &profile,
                         const std::unordered_map<std::string, std::string> &aliases)
{
    TasteProfile canonical = profile;
    canonical.genres.clear();
    double retained = 0.0;
    bool dropped = false;
    for (const auto &[k, v] : profile.genres) {
        const std::string label = GenreTags::canonical(k, aliases);
        if (genreLabel(label)) {
            canonical.genres[label] += v;
            retained += v;
        } else {
            dropped = true;
        }
    }
    if (dropped && retained > 0.0) {
        for (auto &[k, share] : canonical.genres) {
            share /= retained;
        }
    }
    // Adding hundredths can end one rounding step above a whole share.
    for (auto &[k, share] : canonical.genres) {
        share = std::min(share, 1.0);
    }
    return canonical;
}

double similarity(const TasteProfile &profile, const TrackScorer::Candidate &candidate)
{
    double genre = 0.0;
    for (const std::string &label : candidate.genresFolded) {
        if (const auto it = profile.genres.find(label); it != profile.genres.end()) {
            genre = std::max(genre, it->second);
        }
    }
    double features = 0.0;
    for (const auto &[key, q] : profile.features) {
        const bool tempo = key == "tempo_bpm";
        const double value = tempo ? candidate.tempoBpm : candidate.energy;
        if (!std::isfinite(value) || (tempo ? value <= 0.0 || value > 1000.0 : value < 0.0 || value > 1.0)) {
            continue;
        }
        const double scale = std::max(q.q75 - q.q25, tempo ? 20.0 : 0.1);
        features += std::max(0.0, 1.0 - std::abs(value - q.q50) / scale);
    }
    if (!profile.features.empty()) {
        features /= static_cast<double>(profile.features.size());
    }
    return std::clamp(2.0 * genre + features, 0.0, MaximumScore);
}

std::string storagePath()
{
    const std::filesystem::path p = std::filesystem::path(AppPaths::configDir())
        / "radio-taste-seeds.json";
    return p.string();
}

bool load(std::map<std::string, TasteProfile> *profiles, std::string *error)
{
    if (error != nullptr) {
        error->clear();
    }
    std::map<std::string, TasteProfile> loaded;
    const std::string path = storagePath();
    std::error_code ec;
    if (!std::filesystem::exists(std::filesystem::path(path), ec)) {
        profiles->clear();
        return true;
    }
    std::string bytes;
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
        return reject(error, "Invalid local taste seed store.");
    }
    for (const Json &value : *profilesArr) {
        if (!value.is_object() || !keys(value, {"name", "profile"}, {}, error)) {
            return reject(error, "Invalid or duplicate local taste seed.");
        }
        const std::string name = muzaiten::native::getString(value, "name");
        const Json *profileObj = muzaiten::native::getObject(value, "profile");
        TasteProfile profile;
        const std::string dumpedProfile = profileObj != nullptr ? serializeIndented(*profileObj) : std::string{};
        if (!validName(name) || loaded.contains(name) || profileObj == nullptr
            || !parse(dumpedProfile, &profile, error)) {
            return reject(error, "Invalid or duplicate local taste seed.");
        }
        loaded.emplace(name, std::move(profile));
    }
    *profiles = std::move(loaded);
    return true;
}

bool importProfile(const std::string &name, const TasteProfile &profile, bool replace, bool dryRun, std::string *error)
{
    std::string bytes;
    if (!validName(name)) {
        return reject(error, "Taste seed name must be 1 to 100 printable characters without slashes or surrounding whitespace.");
    }
    if (!encode(profile, &bytes, error)) {
        return false;
    }
    FeatureStoreLock::FileLock lock(storagePath() + ".lock");
    if (!dryRun && !lock.tryLock(30'000)) {
        return reject(error, "Taste seed store is busy.");
    }
    std::map<std::string, TasteProfile> profiles;
    if (!load(&profiles, error)) {
        return false;
    }
    if (dryRun) {
        return true;
    }
    if (profiles.contains(name) && !replace) {
        return reject(error, "Taste seed already exists. Explicit replacement is required.");
    }
    profiles[name] = profile;
    return saveSeeds(profiles, error);
}

bool remove(const std::string &name, std::string *error)
{
    FeatureStoreLock::FileLock lock(storagePath() + ".lock");
    if (!lock.tryLock(30'000)) {
        return reject(error, "Taste seed store is busy.");
    }
    std::map<std::string, TasteProfile> profiles;
    if (!load(&profiles, error)) {
        return false;
    }
    if (profiles.erase(name) == 0) {
        return reject(error, "Taste seed not found.");
    }
    return saveSeeds(profiles, error);
}

} // namespace TasteProfiles
