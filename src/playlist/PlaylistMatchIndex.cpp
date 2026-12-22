#include "playlist/PlaylistMatchIndex.h"

#include "db/Database.h"
#include "search/Exclusion.h"
#include "search/RankConfig.h"
#include "search/SearchRecord.h"

#include <QString>

#include <algorithm>
#include <memory>

namespace PlaylistImport {

std::optional<Search::SearchIndex> buildMatchIndex(Database &db,
                                                  const std::function<bool()> &cancelled)
{
    constexpr int kBatchRows = 2000;
    const Search::RankConfig rank =
        Search::RankConfig::fromJsonString(db.setting(QStringLiteral("search.ranking")));
    QVector<Search::ExcludeMatcher> excludes;
    excludes.reserve(rank.excludes.size());
    for (const Search::ExcludeRule &rule : rank.excludes) {
        Search::ExcludeMatcher matcher(rule);
        if (matcher.isValid()) {
            excludes.append(matcher);
        }
    }
    const auto excluded = [&excludes](const Search::SearchRecord &rec) {
        if (rec.source != Search::TrackSource::Local) {
            return true;
        }
        for (const Search::ExcludeMatcher &m : excludes) {
            if (m.matches(rec)) {
                return true;
            }
        }
        return false;
    };

    // The stream yields every local track before any MPD one, so the first MPD
    // record ends the library tracks.
    const std::unique_ptr<TrackSearchCursor> cursor = db.beginTrackSearchStream();
    Search::SearchIndex index;
    QVector<Search::SearchRecord> batch;
    for (bool more = true; more;) {
        if (cancelled()) {
            return std::nullopt;
        }
        more = cursor->nextBatch(kBatchRows, batch);
        const bool libraryEnded = std::ranges::any_of(batch, [](const Search::SearchRecord &rec) {
            return rec.source != Search::TrackSource::Local;
        });
        batch.erase(std::remove_if(batch.begin(), batch.end(), excluded), batch.end());
        index.append(std::move(batch));
        batch = {};
        more = more && !libraryEnded;
    }
    if (cancelled() || !cursor->lastError().isEmpty()) {
        return std::nullopt;
    }
    return index;
}

Search::SearchIndex buildMatchIndex(Database &db)
{
    auto built = buildMatchIndex(db, [] { return false; });
    return built ? std::move(*built) : Search::SearchIndex{};
}

} // namespace PlaylistImport
