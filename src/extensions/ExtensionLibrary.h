#pragma once

#include "core/Track.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "extensions/ExtensionTypes.h"
#include "extensions/ServiceRouting.h"
#include "native/Json.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

struct ExtensionQueueBridge {
    std::function<std::vector<Track>()> currentQueue;
    using EnqueueCompletion = std::function<void(const muzaiten::domain::CoreCommandOutcome *)>;
    std::function<EnqueueCompletion(bool playNext)> beginEnqueue;
};

namespace ExtensionLibrary {

inline constexpr int maxPageLimit = 64;
inline constexpr int defaultPageLimit = 50;
inline constexpr int maxEnqueueItems = 200;
inline constexpr std::size_t maxCursorsPerExtension = 64;

struct ReadPosition {
    std::string afterListing;
    std::size_t offset = 0;
    std::size_t queuePlace = 0;
    std::optional<std::uint64_t> revision;
};

struct CursorState {
    std::uint64_t processGeneration = 0;
    std::string connectionId;
    std::int64_t connectionGeneration = 0;
    std::string queryDigest;
    ReadPosition position;
};

struct ReadRequest {
    enum class Query { Sources, Personal, QueueOccurrences };
    Query query = Query::Sources;
    int limit = defaultPageLimit;
    std::string cursor;
    std::vector<std::string> listings;
    std::vector<std::string> subjects;
    bool includeFileLocators = false;
    std::string queryDigest;
};

struct ReadResponse {
    std::uint64_t revision = 0;
    muzaiten::native::Json items = muzaiten::native::Json::array();
    bool hasMore = false;
    ReadPosition next;
};

struct ParsedCommand {
    std::string operationId;
    std::string commandName;
    muzaiten::domain::CoreCommand coreCommand;
    bool playNext = false;
};

std::expected<ReadRequest, std::string> parseReadRequest(const muzaiten::native::Json &params, bool allowFileLocators);

std::expected<ReadResponse, std::string> executeRead(const muzaiten::domain::CorePath &corePath,
                                                     const std::string &extensionId,
                                                     const std::string &connectionId,
                                                     const ReadRequest &request,
                                                     ReadPosition position,
                                                     bool allowFileLocators,
                                                     const std::vector<Track> &liveQueueFallback,
                                                     const std::function<bool()> &cancelled,
                                                     std::shared_ptr<const ServiceRoutingTable> routing = {},
                                                     PublicMetadataCacheLookup publicCacheLookup = {});

std::expected<ParsedCommand, std::string> parseCommandRequest(const std::string &extensionId,
                                                              const std::string &connectionId,
                                                              const muzaiten::native::Json &params,
                                                              const std::vector<std::string> &allowedServices = {});

std::string mapCoreError(const muzaiten::domain::CoreError &error);

muzaiten::native::Json formatCommandReply(const ParsedCommand &parsed,
                                          const muzaiten::domain::CoreCommandOutcome &outcome,
                                          const std::optional<ExtensionConnectionRef> &connection);

} // namespace ExtensionLibrary
