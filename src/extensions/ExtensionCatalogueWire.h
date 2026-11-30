#pragma once

#include "extensions/ExtensionCatalogue.h"

namespace ExtensionCatalogue::Wire {
inline constexpr qsizetype maxNavigations = 32;
inline constexpr qsizetype maxPending = 8;
inline constexpr int deadlineMs = 8000;

struct Request {
    QString method;
    QJsonObject params;
};
std::optional<CatalogueInvocation> invocation(const QJsonValue &value);
bool validActionInput(const CatalogueInvocation &form, const QJsonObject &input);

std::optional<Request> encode(const Query &query, const ExtensionConnectionRef &connection);

struct Decoded {
    std::variant<Page, Item> content;
    QString next;
    qsizetype retainedBytes = 0;
    Presentation presentation;
    QVector<Item> detailItems;
    std::optional<int> detailTotalCount;
    bool detailDynamic = false;
};
std::optional<Decoded> decode(const QJsonObject &response, const Query &query);
}
