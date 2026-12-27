#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Case-folded title, artist and album of every listen, newest first, with the
// row identity that hydrates each one. Immutable once published, so reader
// lanes share one instance.
class HistoryFilterIndex final {
public:
    // Names the exact store contents an index was built from.
    struct Stamp {
        std::string origin;         // History writer; empty for the legacy store
        std::uint64_t revision = 0; // History frontier, or the newest legacy listen id
        std::uint64_t rows = 0;     // legacy listen count; zero for History

        bool operator==(const Stamp &) const = default;
    };

    void add(std::int64_t row, std::string_view title, std::string_view artist, std::string_view album);
    void finish(Stamp stamp, std::optional<std::string> titleStamp);

    [[nodiscard]] const Stamp &stamp() const { return m_stamp; }
    // Present when at least one title came from the Core catalogue: the index
    // then also depends on that catalogue's committed state.
    [[nodiscard]] const std::optional<std::string> &titleStamp() const { return m_titleStamp; }

    // Rows whose title, artist or album contains the text, in display order,
    // under containsCaseInsensitive's folding. Returns nullopt for text that
    // holds the field separator, which the index cannot tell from a boundary.
    [[nodiscard]] std::optional<std::vector<std::int64_t>> matches(std::string_view text) const;

private:
    // Never part of valid UTF-8, so ordinary text cannot match across fields.
    static constexpr char separator = '\xff';

    std::string m_text;
    std::vector<std::size_t> m_ends; // one past each listen's last separator
    std::vector<std::int64_t> m_rows;
    Stamp m_stamp;
    std::optional<std::string> m_titleStamp;
};

// The reader lanes' shared index. Building holds `building`, so concurrent
// filters wait for one build instead of repeating it.
class HistoryFilterCache final {
public:
    std::mutex building;

    [[nodiscard]] std::shared_ptr<const HistoryFilterIndex> get() const
    {
        const std::scoped_lock lock(m_mutex);
        return m_index;
    }
    void set(std::shared_ptr<const HistoryFilterIndex> index)
    {
        // The replaced index is freed after the lock is released.
        const std::scoped_lock lock(m_mutex);
        m_index.swap(index);
    }

private:
    mutable std::mutex m_mutex;
    std::shared_ptr<const HistoryFilterIndex> m_index;
};
