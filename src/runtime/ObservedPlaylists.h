#pragma once

#include "app/AppPaths.h"
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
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

    QJsonArray list(QString *error = nullptr) const;
    QJsonArray history(const QString &id, QString *error = nullptr) const;
    QJsonObject read(const QString &id, const QString &revision = {}, QString *error = nullptr) const;
    QJsonObject lookup(const QString &service, const QString &account, const QString &key,
                       QString *error = nullptr) const;
    QVector<ArtworkReceipt> readArtworkReceipts(const QJsonArray &items, QString *error = nullptr) const;
    // appendTo names the preceding accepted result of this live cursor chain.
    QJsonObject observe(const QJsonObject &result, QString *error = nullptr, const QString &appendTo = {}) const;
    QJsonObject commit(const QString &id, const QString &expectedRevision, const QJsonArray &items,
                       QString *error = nullptr, const QString &title = {}) const;
    QJsonObject fork(const QString &title, const QJsonArray &items, QString *error = nullptr,
                     bool captureArtwork = false) const;
    QJsonObject follow(const QString &id, const QString &head, const QString &observation, QString *error) const;
    QJsonObject preserveRemote(const QString &extension, const QString &account, qint64 generation,
                               const QString &service, const ExtensionPlaylistDetail &detail,
                               QString *error = nullptr, const QString &verifiedConnection = {}) const;
    QJsonObject exportMzt(const QString &id, const QString &revision = {}, QString *error = nullptr,
                          bool sharing = false, bool includePersonal = false, const QString &file = {}) const;

private:
    AppPaths::Profile m_profile;
};
