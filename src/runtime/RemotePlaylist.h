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
    muzaiten::native::Json affected = muzaiten::native::Json::array();
    int added = 0;
    int moved = 0;
    int readded = 0;
    int removed = 0;
    QString newTitle;
    QString description;
    bool partialSource = false;

    bool switchOnly() const;
    bool isCreate() const;
    bool confirmed(const muzaiten::native::Json &args) const;
    muzaiten::native::Json preview(const ExtensionPlaylistDetail &before) const;
    muzaiten::native::Json createPreview(int skipped = 0) const;
};

muzaiten::native::Json editableTargets(const ExtensionPlaylistList &list, const QString &only = {});
bool complete(const ExtensionPlaylistDetail &detail);
bool sameSnapshot(const ExtensionPlaylistDetail &before, const ExtensionPlaylistDetail &fresh);
Plan plan(const ExtensionPlaylistDetail &before, const QVector<Row> &desired, const QString &mode);
Plan planSync(const ExtensionPlaylistDetail &before, const QVector<Row> &desired,
              const QString &desiredTitle, bool sourceComplete);
Plan planCreate(const QString &title, const QString &description, const QVector<Row> &desired);
Plan planSelected(const ExtensionPlaylistDetail &before, const muzaiten::native::Json &basis,
                  const muzaiten::native::Json &projection, const muzaiten::native::Json &hunkIds);
bool matchesEffects(const ExtensionPlaylistDetail &before, const Plan &plan, const ExtensionPlaylistDetail &after);
bool verified(const ExtensionPlaylistDetail &before, const Plan &plan,
              const ExtensionPlaylistApplyResult &receipt, const ExtensionPlaylistDetail &after);
bool verifiedCreate(const Plan &plan, const ExtensionPlaylistApplyResult &receipt,
                    const ExtensionPlaylistDetail &after);

} // namespace RemotePlaylist
