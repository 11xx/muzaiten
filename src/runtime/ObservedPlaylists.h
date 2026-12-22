#pragma once

#include "app/AppPaths.h"
#include "native/Json.h"
#include <QHash>
#include <QVector>

struct ExtensionPlaylistDetail;

// A profile-local archive. Construction does no I/O. Only accepted, cumulative
// playlist details may be observed. Read records carry evidence, never authority.
class ObservedPlaylists final {
public:
    struct ArtworkReceipt {
        QString recordingId;
        QString listingId;
        QString sha256;
    };

    explicit ObservedPlaylists(const AppPaths::Profile &profile) : m_profile(profile) {}

    muzaiten::native::Json list(QString *error = nullptr) const;
    muzaiten::native::Json history(const QString &id, QString *error = nullptr) const;
    muzaiten::native::Json read(const QString &id, const QString &revision = {}, QString *error = nullptr) const;
    muzaiten::native::Json lookup(const QString &service, const QString &account, const QString &key,
                                  QString *error = nullptr) const;
    QVector<ArtworkReceipt> readArtworkReceipts(const muzaiten::native::Json &items, QString *error = nullptr) const;
    // appendTo names the preceding accepted result of this live cursor chain.
    muzaiten::native::Json observe(const muzaiten::native::Json &result, QString *error = nullptr, const QString &appendTo = {}) const;
    muzaiten::native::Json commit(const QString &id, const QString &expectedRevision, const muzaiten::native::Json &items,
                                  QString *error = nullptr, const QString &title = {}) const;
    muzaiten::native::Json fork(const QString &title, const muzaiten::native::Json &items, QString *error = nullptr,
                                bool captureArtwork = false) const;
    muzaiten::native::Json follow(const QString &id, const QString &head, const QString &observation, QString *error) const;
    muzaiten::native::Json preserveRemote(const QString &extension, const QString &account, qint64 generation,
                                          const QString &service, const ExtensionPlaylistDetail &detail,
                                          QString *error = nullptr, const QString &verifiedConnection = {}) const;
    muzaiten::native::Json exportMzt(const QString &id, const QString &revision = {}, QString *error = nullptr,
                                     bool sharing = false, bool includePersonal = false, const QString &file = {}) const;

private:
    AppPaths::Profile m_profile;
};
