#pragma once

#include "search/IndexCache.h"

namespace muzaiten::domain { class CorePath; class CoreStore; }

namespace Search {

// The caller holds a profile DB read transaction. This object pins the
// selected Core snapshot while the profile cursor and Core projection run.
class SelectedSearchSource {
public:
    SelectedSearchSource(const Database &profile, const muzaiten::domain::CorePath &path);
    ~SelectedSearchSource();

    const CacheSignature &signature() const { return m_signature; }
    QVector<SearchRecord> read(const std::function<bool()> &cancelled) const;

private:
    const Database &m_profile;
    std::unique_ptr<muzaiten::domain::CoreStore> m_core;
    std::optional<std::vector<std::string>> m_roots;
    CacheSignature m_signature;
    QString m_mpdDirectory;
};

QString scopedCachePath(const muzaiten::domain::CorePath *path);
CacheSignature liveSignature(Database &profile, const muzaiten::domain::CorePath *path);

} // namespace Search
