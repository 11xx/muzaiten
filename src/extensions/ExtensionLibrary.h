#pragma once

#include "core/Track.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "extensions/ExtensionTypes.h"
#include "extensions/ServiceRouting.h"

#include "native/Json.h"

#include <QByteArray>
#include <QString>
#include <QStringList>
#include <QVector>

#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

struct ExtensionQueueBridge {
    std::function<QVector<Track>()> currentQueue;
    using EnqueueCompletion = std::function<void(const muzaiten::domain::CoreCommandOutcome *)>;
    std::function<EnqueueCompletion(bool playNext)> beginEnqueue;
};

namespace ExtensionLibrary {

inline constexpr int maxPageLimit = 64;
inline constexpr int defaultPageLimit = 50;
inline constexpr int maxEnqueueItems = 200;
inline constexpr qsizetype maxCursorsPerExtension = 64;

struct ReadPosition {
    QString afterListing;
    qsizetype offset = 0;
    qsizetype queuePlace = 0;
    std::optional<quint64> revision;
};

struct CursorState {
    quint64 processGeneration = 0;
    QString connectionId;
    qint64 connectionGeneration = 0;
    QByteArray queryDigest;
    ReadPosition position;
};

struct ReadRequest {
    enum class Query { Sources, Personal, QueueOccurrences };
    Query query = Query::Sources;
    int limit = defaultPageLimit;
    QString cursor;
    QStringList listings;
    QStringList subjects;
    bool includeFileLocators = false;
    QByteArray queryDigest;
};

struct ReadResponse {
    quint64 revision = 0;
    muzaiten::native::Json items = muzaiten::native::Json::array();
    bool hasMore = false;
    ReadPosition next;
};

struct ParsedCommand {
    QString operationId;
    QString commandName;
    muzaiten::domain::CoreCommand coreCommand;
    bool playNext = false;
};

std::expected<ReadRequest, QString> parseReadRequest(const muzaiten::native::Json &params, bool allowFileLocators);

std::expected<ReadResponse, QString> executeRead(const muzaiten::domain::CorePath &corePath,
                                                 const QString &extensionId,
                                                 const QString &connectionId,
                                                 const ReadRequest &request,
                                                 ReadPosition position,
                                                 bool allowFileLocators,
                                                 const QVector<Track> &liveQueueFallback,
                                                 const std::function<bool()> &cancelled,
                                                 std::shared_ptr<const ServiceRoutingTable> routing = {},
                                                 PublicMetadataCacheLookup publicCacheLookup = {});

std::expected<ParsedCommand, QString> parseCommandRequest(const QString &extensionId,
                                                          const QString &connectionId,
                                                          const muzaiten::native::Json &params,
                                                          const QStringList &allowedServices = {});

QString mapCoreError(const muzaiten::domain::CoreError &error);

muzaiten::native::Json formatCommandReply(const ParsedCommand &parsed,
                                          const muzaiten::domain::CoreCommandOutcome &outcome,
                                          const std::optional<ExtensionConnectionRef> &connection);

} // namespace ExtensionLibrary
