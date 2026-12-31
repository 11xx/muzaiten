#pragma once

#include "core/MusicSort.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Everything that decides which songs of the older library store are listed, and
// in which order. The read uses these fields and nothing else of the request.
struct TrackListing {
    std::string artist;
    std::vector<std::string> albums;
    std::string filter;
    MusicSort::SortField field = MusicSort::SortField::TrackNumber;
    MusicSort::SortDirection direction = MusicSort::SortDirection::Ascending;
    // Songs known only by the names guessed from their path.
    bool guessedSongs = false;

    // Differs whenever a field differs. The binding names every field, so that
    // a new one does not compile until the key holds it.
    [[nodiscard]] std::string key() const
    {
        const auto &[ofArtist, ofAlbums, ofFilter, byField, inDirection, withGuessed] = *this;
        std::string key;
        const auto add = [&key](std::string_view text) { key.append(std::to_string(text.size())).append(1, ':').append(text); };
        add(ofArtist);
        add(ofFilter);
        add(MusicSort::sortFieldToString(byField));
        add(inDirection == MusicSort::SortDirection::Descending ? "-" : "+");
        add(withGuessed ? "guessed" : "");
        for (const std::string &album : ofAlbums) add(album);
        return key;
    }
};

// Row ids of recent track listings over the older library store, in display
// order. A key names the store contents along with the listing, so a listing is
// never served after the songs in it change. The reader lanes share one
// instance. A list of 100,000 songs takes 800 KB.
class TrackOrderCache final {
public:
    using Ids = std::shared_ptr<const std::vector<std::int64_t>>;

    // Held while a listing is built, so that lanes wait for one build instead
    // of repeating it.
    std::mutex building;

    [[nodiscard]] Ids find(std::string_view key)
    {
        const std::scoped_lock lock(m_mutex);
        const auto held = std::ranges::find(m_entries, key, &Entry::key);
        if (held == m_entries.end()) return nullptr;
        std::rotate(held, held + 1, m_entries.end());
        return m_entries.back().ids;
    }
    void remember(std::string key, Ids ids)
    {
        const std::scoped_lock lock(m_mutex);
        std::erase_if(m_entries, [&](const Entry &entry) { return entry.key == key; });
        if (m_entries.size() >= maxEntries) m_entries.erase(m_entries.begin());
        m_entries.push_back({std::move(key), std::move(ids)});
    }

private:
    static constexpr std::size_t maxEntries = 4;
    struct Entry {
        std::string key;
        Ids ids;
    };
    std::mutex m_mutex;
    std::vector<Entry> m_entries; // most recently used last
};
