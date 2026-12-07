#pragma once

#include <QString>
#include <QStringView>

namespace muzaiten {

// Typed namespaced identity carrying the owning store_generation alongside its
// local identifier so cross-generation references can be fenced before dispatch.
template <typename Tag>
struct TypedId {
    QString storeGeneration;
    QString value;

    bool isEmpty() const { return value.isEmpty(); }
    bool hasGeneration() const { return !storeGeneration.isEmpty(); }
    bool isValid() const { return !storeGeneration.isEmpty() && !value.isEmpty(); }
    bool matchesGeneration(QStringView expectedGeneration) const
    {
        return !expectedGeneration.isEmpty() && storeGeneration == expectedGeneration;
    }

    bool operator==(const TypedId &) const = default;
};

struct OccurrenceIdTag {};
struct PlayInstanceIdTag {};
struct RecordingIdTag {};
struct CommandIdTag {};

using OccurrenceIdRef = TypedId<OccurrenceIdTag>;
using PlayInstanceIdRef = TypedId<PlayInstanceIdTag>;
using RecordingIdRef = TypedId<RecordingIdTag>;
using CommandIdRef = TypedId<CommandIdTag>;

} // namespace muzaiten
