#pragma once

#include "search/IndexCache.h"

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class Database;
namespace muzaiten::domain { class CorePath; class CoreStore; }

namespace Search {

struct SearchReadBudgets {
    std::ptrdiff_t browseMemoryBytes = 128 * 1024 * 1024;
    std::ptrdiff_t maxRecords = 300000;
};

// The caller holds a profile DB read transaction. This object pins the
// selected Core snapshot for the local and MPD projections.
class SelectedSearchSource {
public:
    using Budgets = SearchReadBudgets;

    SelectedSearchSource(const Database &profile, const muzaiten::domain::CorePath &path,
        Budgets budgets = {});
    ~SelectedSearchSource();

    const CacheSignature &signature() const { return m_signature; }
    std::vector<SearchRecord> read(const std::function<bool()> &cancelled) const;

private:
    std::unique_ptr<muzaiten::domain::CoreStore> m_core;
    std::optional<std::vector<std::string>> m_roots;
    std::vector<std::string> m_excludedDirectories;
    CacheSignature m_signature;
    Budgets m_budgets;
};

std::string scopedCachePath(const muzaiten::domain::CorePath *path);
CacheSignature readSelectedSignature(const Database &profile, const muzaiten::domain::CorePath &path,
    const muzaiten::domain::CoreStore &core);
CacheSignature liveSignature(Database &profile, const muzaiten::domain::CorePath *path);

// Every rating the Core store holds for the installed listener, by recording.
// A cleared rating is present with no stars. Rating edits do not move the
// catalogue revision, so an index whose signature still matches is brought in
// line with these after it is opened.
StoredRatings readStoredRatings(const muzaiten::domain::CoreStore &core,
    const std::function<bool()> &cancelled = {});

} // namespace Search
