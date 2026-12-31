#include "features/AudioAnalysisData.h"
#include "domain/CoreStore.h"

#include "core/MetadataBlob.h"
#include "core/Track.h"
#include "db/Database.h"
#include "db/SqlUtil.h"
#include "features/QualityRank.h"
#include "native/SqliteDb.h"
#include "native/Utf8.h"
#include "reco/SelectedRadioLibrary.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <vector>

namespace {

std::vector<std::string> mediaTagsForPath(const Database &db, const std::string &path)
{
    std::vector<std::string> media;
    const MetadataBlob::FullMetadata metadata = db.fullMetadata(path);
    for (const auto &[key, vals] : metadata.tags) {
        if (muzaiten::native::equalsIgnoreCaseAscii(key, "MEDIA")) {
            for (const auto &v : vals) media.push_back(v);
        }
    }
    return media;
}

QualityRank::Copy qualityCopyForTrack(const Track &track, const std::vector<std::string> &mediaTags)
{
    return QualityRank::Copy{
        track.path,
        track.codec,
        track.bitDepth,
        track.sampleRateHz,
        track.bitrateKbps,
        mediaTags,
    };
}

std::string joinStrings(const std::vector<std::string> &parts, std::string_view sep)
{
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) {
            out.append(sep);
        }
        out.append(parts[i]);
    }
    return out;
}

std::string qualitySummary(const Track &track, const std::vector<std::string> &mediaTags, int qualityScore)
{
    std::vector<std::string> parts;
    if (!track.codec.empty()) {
        parts.push_back(track.codec);
    }
    if (track.bitDepth > 0 || track.sampleRateHz > 0) {
        std::string rateDepth;
        if (track.bitDepth > 0) {
            rateDepth += std::to_string(track.bitDepth) + "bit";
        }
        if (track.sampleRateHz > 0) {
            if (!rateDepth.empty()) {
                rateDepth.push_back('/');
            }
            rateDepth += std::to_string(track.sampleRateHz) + "Hz";
        }
        parts.push_back(std::move(rateDepth));
    }
    if (track.bitrateKbps > 0) {
        parts.push_back(std::to_string(track.bitrateKbps) + "kbps");
    }
    if (!mediaTags.empty()) {
        parts.push_back("MEDIA=" + joinStrings(mediaTags, "|"));
    }
    parts.push_back("score=" + std::to_string(qualityScore));
    return joinStrings(parts, " ");
}

std::unordered_map<std::string, std::string> loadMetaRows(const std::string &featuresPath)
{
    std::unordered_map<std::string, std::string> values;
    muzaiten::native::SqliteOpenOptions opts;
    opts.readOnly = true;
    opts.createIfMissing = false;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = 5000;
    auto opened = muzaiten::native::SqliteDb::open(std::filesystem::path(featuresPath), opts);
    if (opened) {
        if (auto stmt = opened->prepare("SELECT key, value FROM meta;")) {
            while (auto row = stmt->step()) {
                if (!*row) break;
                values.insert_or_assign(SqlUtil::columnString(*stmt, 0),
                                        SqlUtil::columnString(*stmt, 1));
            }
        }
    }
    return values;
}

int intMeta(const std::unordered_map<std::string, std::string> &meta, const std::string &key)
{
    const auto it = meta.find(key);
    if (it == meta.end()) return 0;
    const std::string_view sv = muzaiten::native::trim(it->second);
    int value = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), value);
    return (ec == std::errc{} && ptr == sv.data() + sv.size()) ? value : 0;
}

std::int64_t int64Meta(const std::unordered_map<std::string, std::string> &meta, const std::string &key)
{
    const auto it = meta.find(key);
    if (it == meta.end()) return 0;
    const std::string_view sv = muzaiten::native::trim(it->second);
    std::int64_t value = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), value);
    return (ec == std::errc{} && ptr == sv.data() + sv.size()) ? value : 0;
}

double doubleMeta(const std::unordered_map<std::string, std::string> &meta, const std::string &key)
{
    const auto it = meta.find(key);
    if (it == meta.end() || it->second.empty()) return 0.0;
    char *end = nullptr;
    const double value = std::strtod(it->second.c_str(), &end);
    return (end != nullptr && end != it->second.c_str() && *end == '\0' && std::isfinite(value))
        ? value : 0.0;
}

std::string formatFixed1(double value)
{
    char buf[64]{};
    std::snprintf(buf, sizeof(buf), "%.1f", value);
    return std::string(buf);
}

} // namespace

namespace AudioAnalysisData {

std::string compactDuration(std::int64_t seconds)
{
    seconds = std::max<std::int64_t>(0, seconds);
    const std::int64_t hours = seconds / 3600;
    const std::int64_t minutes = (seconds % 3600) / 60;
    const std::int64_t secs = seconds % 60;
    char buf[64]{};
    if (hours > 0) {
        std::snprintf(buf, sizeof(buf), "%lldh%02lldm",
                      static_cast<long long>(hours), static_cast<long long>(minutes));
        return std::string(buf);
    }
    if (minutes > 0) {
        std::snprintf(buf, sizeof(buf), "%lldm%02llds",
                      static_cast<long long>(minutes), static_cast<long long>(secs));
        return std::string(buf);
    }
    return std::to_string(secs) + "s";
}

std::string clockDuration(std::int64_t seconds)
{
    seconds = std::max<std::int64_t>(0, seconds);
    const std::int64_t hours = seconds / 3600;
    const std::int64_t minutes = (seconds % 3600) / 60;
    const std::int64_t secs = seconds % 60;
    char buf[64]{};
    if (hours > 0) {
        std::snprintf(buf, sizeof(buf), "%lld:%02lld:%02lld",
                      static_cast<long long>(hours), static_cast<long long>(minutes),
                      static_cast<long long>(secs));
        return std::string(buf);
    }
    std::snprintf(buf, sizeof(buf), "%02lld:%02lld",
                  static_cast<long long>(minutes), static_cast<long long>(secs));
    return std::string(buf);
}

std::string spacedDuration(std::int64_t seconds)
{
    seconds = std::max<std::int64_t>(0, seconds);
    const std::int64_t hours = seconds / 3600;
    const std::int64_t minutes = (seconds % 3600) / 60;
    const std::int64_t secs = seconds % 60;
    if (hours > 0) {
        return std::to_string(hours) + "h " + std::to_string(minutes) + "m " + std::to_string(secs) + "s";
    }
    if (minutes > 0) {
        return std::to_string(minutes) + "m " + std::to_string(secs) + "s";
    }
    return std::to_string(secs) + "s";
}

std::string phaseLabel(LiveStatus::Phase phase)
{
    switch (phase) {
    case LiveStatus::Phase::AnalyzingFiles:
        return "Analyzing files";
    case LiveStatus::Phase::Grouping:
        return "Grouping";
    case LiveStatus::Phase::WritingFeatures:
        return "Writing features";
    case LiveStatus::Phase::SemanticEmbeddings:
        return "Generating semantic embeddings";
    case LiveStatus::Phase::SemanticNeighbors:
        return "Building audio-similarity neighbors";
    case LiveStatus::Phase::ModelDownload:
        return "Downloading semantic model";
    case LiveStatus::Phase::ModelConvert:
        return "Preparing model";
    case LiveStatus::Phase::Idle:
        break;
    }
    return "Idle";
}

std::string progressLabel(const LiveStatus &status)
{
    std::string label;
    if (status.phase == LiveStatus::Phase::ModelConvert) {
        label = "Preparing model\xE2\x80\xA6 " + std::to_string(status.analyzed)
            + "/" + std::to_string(status.total) + " steps";
    } else if (status.phase == LiveStatus::Phase::ModelDownload) {
        // Byte counts read poorly at menu width; a percentage carries the
        // same information.
        const double percent = status.total > 0 ? status.analyzed * 100.0 / status.total : 0.0;
        label = "Downloading semantic model\xE2\x80\xA6 " + formatFixed1(percent) + "%";
    } else if (status.phase == LiveStatus::Phase::SemanticEmbeddings) {
        // Each semantic phase names itself: "Writing features" for an
        // hours-long embedding pass reads as a scalar bookkeeping step and
        // hides what the machine is actually doing.
        label = "Generating semantic embeddings\xE2\x80\xA6 " + std::to_string(status.analyzed)
            + "/" + std::to_string(status.total) + " groups";
    } else if (status.phase == LiveStatus::Phase::SemanticNeighbors) {
        label = "Building similarity neighbors\xE2\x80\xA6 " + std::to_string(status.analyzed)
            + "/" + std::to_string(status.total) + " groups";
    } else if (status.phase == LiveStatus::Phase::WritingFeatures) {
        label = "Writing features\xE2\x80\xA6 " + std::to_string(status.analyzed)
            + "/" + std::to_string(status.total) + " groups";
    } else if (status.phase == LiveStatus::Phase::Grouping) {
        label = "Grouping\xE2\x80\xA6";
    } else {
        // File-phase label is byte-stable for existing tests and menu UX.
        label = "Analyzing\xE2\x80\xA6 " + std::to_string(status.analyzed)
            + "/" + std::to_string(status.total);
    }
    if (status.rate >= 0.0) {
        label += " \xC2\xB7 " + formatFixed1(status.rate) + "/s";
    }
    if (status.etaSecs.has_value()) {
        label += " \xC2\xB7 ~" + compactDuration(*status.etaSecs) + " left";
    }
    label += " \xC2\xB7 " + clockDuration(static_cast<std::int64_t>(std::llround(status.elapsedSecs))) + " elapsed";
    return label;
}

std::string finalSummary(int scanned, int skipped, int failed, int groups, double elapsedSecs,
                         int featuresWritten)
{
    const double secsPerTrack = scanned > 0 ? elapsedSecs / static_cast<double>(scanned) : 0.0;
    std::string summary = "Audio analysis: scanned " + std::to_string(scanned)
        + ", skipped " + std::to_string(skipped)
        + ", failed " + std::to_string(failed)
        + ", groups " + std::to_string(groups);
    if (featuresWritten >= 0) {
        summary += ", features written " + std::to_string(featuresWritten);
    }
    summary += " in " + spacedDuration(static_cast<std::int64_t>(std::llround(elapsedSecs)))
        + " (" + formatFixed1(secsPerTrack) + "s/track)";
    return summary;
}

StatusSummary loadStatus(const std::string &featuresPath)
{
    StatusSummary summary;
    summary.path = featuresPath;
    std::error_code ec;
    summary.found = std::filesystem::exists(std::filesystem::path(featuresPath), ec);
    if (!summary.found) {
        summary.message = "features.sqlite not found";
        return summary;
    }

    FeatureStore store(featuresPath);
    summary.open = store.isOpen();
    if (!summary.open) {
        summary.message = "features.sqlite unsupported or unreadable";
        return summary;
    }

    summary.schemaVersion = store.schemaVersion();
    summary.status = store.status();
    const std::unordered_map<std::string, std::string> meta = loadMetaRows(featuresPath);
    if (meta.contains("last_scan_finished_at")) {
        summary.lastRun.present = true;
        summary.lastRun.finishedAt = int64Meta(meta, "last_scan_finished_at");
        summary.lastRun.elapsedSecs = doubleMeta(meta, "last_scan_elapsed_secs");
        summary.lastRun.scanned = intMeta(meta, "last_scan_scanned");
        summary.lastRun.skipped = intMeta(meta, "last_scan_skipped");
        summary.lastRun.failed = intMeta(meta, "last_scan_failed");
        summary.lastRun.meanMsPerTrack = doubleMeta(meta, "last_scan_mean_ms_per_track");
        if (const auto it = meta.find("last_scan_power"); it != meta.end()) {
            summary.lastRun.power = it->second;
        }
    }
    return summary;
}

std::vector<DuplicateGroup> loadDuplicateGroups(Database &db, const FeatureStore &features, int minSize, int limit)
{
    std::vector<DuplicateGroup> groups;
    if (!features.isOpen() || minSize < 1 || limit <= 0) {
        return groups;
    }

    const std::unordered_map<std::int64_t, std::string> pins = db.contentGroupPins();
    const std::vector<std::int64_t> groupIds = features.contentGroupIds(minSize);
    groups.reserve(std::min(groupIds.size(), static_cast<std::size_t>(limit)));
    for (std::int64_t groupId : groupIds) {
        DuplicateGroup group;
        group.groupId = groupId;
        if (const auto pit = pins.find(groupId); pit != pins.end()) {
            group.pinnedPath = pit->second;
        }

        std::vector<QualityRank::Copy> qualityCopies;
        const std::vector<std::string> paths = features.pathsInGroup(groupId);
        group.copies.reserve(paths.size());
        qualityCopies.reserve(paths.size());
        for (const std::string &path : paths) {
            Track track = db.trackForPath(path);
            if (track.path.empty()) {
                continue;
            }
            db.enrichTrackForStatus(track);
            const std::vector<std::string> mediaTags = mediaTagsForPath(db, path);
            const QualityRank::Copy copy = qualityCopyForTrack(track, mediaTags);
            const int score = QualityRank::score(copy);
            qualityCopies.push_back(copy);
            group.copies.push_back({
                groupId,
                track.path,
                track.title,
                track.artistName,
                track.albumTitle,
                track.codec,
                track.bitDepth,
                track.sampleRateHz,
                track.bitrateKbps,
                mediaTags,
                score,
                path == group.pinnedPath,
                false,
                qualitySummary(track, mediaTags, score),
                {},
            });
        }
        if (static_cast<int>(group.copies.size()) < minSize) {
            continue;
        }

        group.bestPath = QualityRank::bestPath(qualityCopies, group.pinnedPath);
        for (DuplicateCopy &copy : group.copies) {
            copy.best = copy.path == group.bestPath;
        }
        std::sort(group.copies.begin(), group.copies.end(), [](const DuplicateCopy &left, const DuplicateCopy &right) {
            if (left.best != right.best) {
                return left.best;
            }
            if (left.qualityScore != right.qualityScore) {
                return left.qualityScore > right.qualityScore;
            }
            return left.path < right.path;
        });

        groups.push_back(std::move(group));
        if (static_cast<int>(groups.size()) >= limit) {
            break;
        }
    }
    return groups;
}

muzaiten::domain::CoreResult<std::vector<DuplicateGroup>> loadDuplicateGroups(
    const muzaiten::domain::CoreStore &core, const Database &config, const FeatureStore &features,
    int minSize, int limit)
{
    using namespace muzaiten::domain;
    std::vector<DuplicateGroup> groups;
    if (!features.isOpen() || minSize < 1 || limit <= 0) {
        return groups;
    }

    const auto files = SelectedRadioLibrary::read(core, config);
    if (!files) {
        return std::unexpected(files.error());
    }
    const auto analysis = SelectedRadioLibrary::analysis(features, *files);
    if (!analysis || !analysis->isOpen()) {
        return std::unexpected(CoreError{CoreErrorCode::Storage, "Selected analysis view is unavailable"});
    }

    const std::vector<std::int64_t> groupIds = analysis->contentGroupIds(minSize);
    groups.reserve(std::min(groupIds.size(), static_cast<std::size_t>(limit)));
    for (std::int64_t groupId : groupIds) {
        DuplicateGroup group;
        group.groupId = groupId;

        std::vector<QualityRank::Copy> qualityCopies;
        const std::vector<std::string> paths = analysis->pathsInGroup(groupId);
        group.copies.reserve(paths.size());
        qualityCopies.reserve(paths.size());
        for (const std::string &path : paths) {
            const auto it = files->find(path);
            if (it == files->end() || !it->second.track.localFile) {
                continue;
            }
            const Track &track = it->second.track;
            const std::vector<std::string> &mediaTags = it->second.media;
            const bool pinned = it->second.contentPin;
            const QualityRank::Copy copy = qualityCopyForTrack(track, mediaTags);
            const int score = QualityRank::score(copy);
            qualityCopies.push_back(copy);
            if (pinned && group.pinnedPath.empty()) {
                group.pinnedPath = track.path;
            }
            group.copies.push_back({
                groupId,
                track.path,
                track.title,
                track.artistName,
                track.albumTitle,
                track.codec,
                track.bitDepth,
                track.sampleRateHz,
                track.bitrateKbps,
                mediaTags,
                score,
                pinned,
                false,
                qualitySummary(track, mediaTags, score),
                track.localFile->id,
            });
        }
        if (static_cast<int>(group.copies.size()) < minSize) {
            continue;
        }

        group.bestPath = QualityRank::bestPath(qualityCopies, group.pinnedPath);
        for (DuplicateCopy &copy : group.copies) {
            copy.best = copy.path == group.bestPath;
        }
        std::sort(group.copies.begin(), group.copies.end(), [](const DuplicateCopy &left, const DuplicateCopy &right) {
            if (left.best != right.best) {
                return left.best;
            }
            if (left.qualityScore != right.qualityScore) {
                return left.qualityScore > right.qualityScore;
            }
            return left.path < right.path;
        });

        groups.push_back(std::move(group));
        if (static_cast<int>(groups.size()) >= limit) {
            break;
        }
    }
    return groups;
}

std::string copyDisplayTitle(const DuplicateCopy &copy)
{
    if (!muzaiten::native::trimUnicode(copy.title).empty()) {
        return copy.title;
    }
    const std::string name = std::filesystem::path(copy.path).filename().string();
    return name.empty() ? copy.path : name;
}

} // namespace AudioAnalysisData
