#pragma once

#include "app/StartupStorage.h"
#include <QHash>

#include <functional>
#include <memory>

class StoreGeneration;

namespace LegacySource {

enum class Store { Library, Playlists, History, State };
QHash<QString, QString> readOriginalScrobbleSettings(const QString &library, const QString &scratchParent,
    const QString &cachePath = {});

// Native owners take a shared lease before opening stores. A source cut
// excludes those owners and takes SQLite's file locks as well.
class ProfileLease {
public:
    ProfileLease(const StoreGeneration &generation, bool create);
    ~ProfileLease();
    ProfileLease(const ProfileLease &) = delete;
    ProfileLease &operator=(const ProfileLease &) = delete;

private:
    int m_fd = -1;
};

struct CaptureOptions {
    QString scratchParent;
    std::function<bool()> stopped;
    bool retainOwners = false;
};

class Capture {
public:
    ~Capture();
    QString path(Store store) const;
    const muzaiten::native::Json &preview() const;
    const QString &originIdentity() const;
    void recheck() const;

private:
    friend std::unique_ptr<Capture> capture(const StoreGeneration &, const CaptureOptions &);
    Capture();
    struct Data;
    std::unique_ptr<Data> m_data;
};

std::unique_ptr<Capture> capture(const StoreGeneration &generation, const CaptureOptions &options = {});
void inspectForStartup(Store store, const QString &path, const QString &scratchParent, bool legacyStores = true);
void withPairSeal(const QString &core, const QString &history, const CaptureOptions &options,
    const std::function<void(const QString &)> &use);

} // namespace LegacySource
