#pragma once

#include "app/AppPaths.h"
#include "app/StoreFile.h"
#include "app/StorePathChecks.h"

#include <QStringList>

#include <memory>
#include <optional>

namespace muzaiten::domain { class CorePath; class HistoryPath; }
namespace LegacySource { class ProfileLease; }

// File handles and checked domain paths carry the selection across
// threads; the adapters still open their connections on the calling thread.
class StoreGeneration final {
public:
    using Refusal = StorePaths::Refusal;

    // Call at the executable's profile boundary, after parsing path overrides
    // and before any I/O. Both success and refusal are fixed for the process.
    enum class DomainSelection { Enabled, Unavailable, LegacyBridge };
    static StoreGeneration process(const QStringList &explicitStorePaths = {},
                                   DomainSelection domain = DomainSelection::Enabled);

    // In-process fixtures with independently managed profiles.
    static StoreGeneration select();
    void checkIsolatedProfile() const;
    void checkAdoptionProfile() const;
    static bool interruptedLegacyAdoption(const AppPaths::Profile &profile);
    static QString legacyAdoptionAnchor(const AppPaths::Profile &profile, const QString &generation);
    static AppPaths::Profile bridgeRuntimeProfile(const AppPaths::Profile &profile, const QString &anchor);
    std::optional<AppPaths::Profile> legacyContinuityProfile() const;
    QString legacySourceIdentity() const;
    bool matchesLegacySourceIdentity(const QString &expected) const;

    std::shared_ptr<const muzaiten::domain::CorePath> selectedCore() const;
    std::shared_ptr<const muzaiten::domain::HistoryPath> selectedHistory() const { return m_selected; }

    StoreFile library(bool create = true) const;
    StoreFile playlists(bool create = true) const;
    StoreFile history(bool create = true) const;
    StoreFile settings(bool create = true) const;
    StoreFile scrobbleDelivery() const;
    // Standalone tools can open database inputs explicitly named on their CLI.
    StoreFile inputFile(QString path) const { return StoreFile(std::move(path)); }
    QString features(bool create = true) const;
    QString artwork(bool create = true) const;
    const AppPaths::Profile &profile() const { return m_profile; }
    const AppPaths::Profile &runtimeProfile() const { return m_bridgeRuntime ? *m_bridgeRuntime : m_profile; }
    bool legacyBridge() const { return m_bridgeRuntime.has_value(); }

private:
    static StoreGeneration select(const QStringList &explicitStorePaths, DomainSelection domain);
    explicit StoreGeneration(AppPaths::Profile profile) : m_profile(std::move(profile)) {}
    AppPaths::Profile m_profile;
    std::optional<AppPaths::Profile> m_bridgeRuntime;
    std::shared_ptr<const muzaiten::domain::HistoryPath> m_selected;
    std::shared_ptr<LegacySource::ProfileLease> m_selectorLease;
};
