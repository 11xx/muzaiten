#pragma once

#include "search/IndexCache.h"

namespace muzaiten::domain { class CorePath; class CoreStore; }

namespace Search {

struct SearchReadBudgets {
    qsizetype browseMemoryBytes = 128 * 1024 * 1024;
    qsizetype maxRecords = 300000;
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
    QVector<SearchRecord> read(const std::function<bool()> &cancelled) const;

private:
    std::unique_ptr<muzaiten::domain::CoreStore> m_core;
    std::optional<std::vector<std::string>> m_roots;
    std::vector<std::string> m_excludedDirectories;
    CacheSignature m_signature;
    Budgets m_budgets;
};

QString scopedCachePath(const muzaiten::domain::CorePath *path);
CacheSignature readSelectedSignature(const Database &profile, const muzaiten::domain::CorePath &path,
    const muzaiten::domain::CoreStore &core);
CacheSignature liveSignature(Database &profile, const muzaiten::domain::CorePath *path);

} // namespace Search
