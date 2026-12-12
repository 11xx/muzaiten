#pragma once

#include "extensions/ExtensionTypes.h"

namespace RemotePlaylist {

struct Row {
    QString item;
    QString key;
    QString title;
    std::optional<qint64> addedAtMs;
    bool operator==(const Row &) const = default;
};

struct Plan {
    QString mode;
    QString error;
    QVector<ExtensionPlaylistDiffOp> ops;
    QVector<Row> expected;
    QJsonArray affected;
    int added = 0;
    int moved = 0;
    int readded = 0;
    int removed = 0;
    QString newTitle;

    bool switchOnly() const;
    bool confirmed(const QJsonObject &args) const;
    QJsonObject preview(const ExtensionPlaylistDetail &before) const;
};

QJsonArray editableTargets(const ExtensionPlaylistList &list, const QString &only = {});
bool complete(const ExtensionPlaylistDetail &detail);
bool sameSnapshot(const ExtensionPlaylistDetail &before, const ExtensionPlaylistDetail &fresh);
Plan plan(const ExtensionPlaylistDetail &before, const QVector<Row> &desired, const QString &mode);
Plan planSelected(const ExtensionPlaylistDetail &before, const QJsonObject &basis,
                  const QJsonObject &projection, const QJsonArray &hunkIds);
bool matchesEffects(const ExtensionPlaylistDetail &before, const Plan &plan, const ExtensionPlaylistDetail &after);
bool verified(const ExtensionPlaylistDetail &before, const Plan &plan,
              const ExtensionPlaylistApplyResult &receipt, const ExtensionPlaylistDetail &after);

} // namespace RemotePlaylist
