#pragma once

#include "app/AppPaths.h"
#include "app/StoreFile.h"

#include <QStringList>
#include <stdexcept>

// The legacy composition point. File handles carry the selection across
// threads; the adapters still open their connections on the calling thread.
class StoreGeneration final {
public:
    class Refusal final : public std::runtime_error {
    public:
        Refusal(QString path, QString message);
        const QString path;
    };

    // Call at the executable's profile boundary, after parsing path overrides
    // and before any I/O. Both success and refusal are fixed for the process.
    static StoreGeneration process(const QStringList &explicitStorePaths = {});

    // In-process fixtures with independently managed profiles.
    static StoreGeneration select();

    StoreFile library(bool create = true) const;
    StoreFile playlists(bool create = true) const;
    StoreFile history(bool create = true) const;
    StoreFile settings(bool create = true) const;
    // Standalone tools can open database inputs explicitly named on their CLI.
    StoreFile inputFile(QString path) const { return StoreFile(std::move(path)); }
    QString features(bool create = true) const;
    QString artwork(bool create = true) const;
    const AppPaths::Profile &profile() const { return m_profile; }

private:
    static StoreGeneration select(const QStringList &explicitStorePaths);
    explicit StoreGeneration(AppPaths::Profile profile) : m_profile(std::move(profile)) {}
    AppPaths::Profile m_profile;
};
