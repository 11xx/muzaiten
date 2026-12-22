#pragma once

#include "core/Track.h"
#include "extensions/ExtensionCatalogue.h"
#include <QHash>
#include <QSet>

class ServiceRoutingTable;

namespace ExtensionCatalogue {
[[nodiscard]] std::optional<Track> projectTrackFromItem(
    const QString &extensionId,
    const QString &connectionId,
    const ServiceRoutingTable *routing,
    const Item &item,
    bool requireDeliverable = true);
}

namespace ExtensionCatalogue::Wire {
inline constexpr qsizetype maxNavigations = 32;
inline constexpr qsizetype maxPending = 8;
inline constexpr int deadlineMs = 8000;

struct Request {
    QString method;
    muzaiten::native::Json params = muzaiten::native::Json::object();
};
std::optional<CatalogueInvocation> invocation(const muzaiten::native::Json &value);
bool validActionInput(const CatalogueInvocation &form, const muzaiten::native::Json &input);

std::optional<Request> encode(const Query &query, const ExtensionConnectionRef &connection);

struct Decoded {
    std::variant<Page, Item> content;
    QString next;
    qsizetype retainedBytes = 0;
    Presentation presentation;
    QVector<Item> detailItems;
    std::optional<int> detailTotalCount;
    bool detailDynamic = false;
    QString collectionKind = QStringLiteral("unknown");
    QString ordering;
};
std::optional<Decoded> decode(const muzaiten::native::Json &response, const Query &query);

// Only accepted pages advance this state. Forked cursors inherit the same prefix.
struct Pagination {
    struct Member {
        Reference ref;
        QString occurrenceKey;
        bool operator==(const Member &) const = default;
    };
    static constexpr qsizetype maxRows = 5000;
    QSet<QString> cursors;
    QHash<QString, Reference> occurrences;
    qsizetype rows = 0;
    std::optional<int> total;
    QString collectionKind = QStringLiteral("unknown");
    QString ordering;
    // Only Queue continuations need the source sequence independent of Queue edits.
    std::optional<QVector<Member>> queuePrefix;
    void forkQueue(const QVector<Item> &items);
    void seedQueue(const muzaiten::native::Json &items, const ExtensionServiceItem &playable);
    bool canRestart() const;
    QString accept(Decoded &page);
};

struct QueueReplay {
    static constexpr int maxPages = 256;
    Pagination fresh;
    enum class Step { Reject, More, Deliver };
    Step advance(const Pagination &source, Decoded &page);
};
}
