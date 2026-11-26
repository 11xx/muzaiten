#pragma once

#include "domain/CoreSql.h"
#include "domain/HistoryStore.h"

namespace muzaiten::domain::detail {

using Stop = std::function<bool()>;
inline constexpr std::size_t historyRecordDecodeBudget = CatalogueBatch::maxBytes;

void checkCancelled(const Stop &cancelled);
std::uint64_t historyFrontier(const Database &sql, bool changed = false);
std::optional<Holding> findHistory(const Database &sql, std::string_view id);
HistoryCommit acceptHistory(const Database &sql, const HistoryBatch &batch, const Stop &cancelled);
HistoryCommit admitHistory(const Database &sql, const HistoryBatch &batch, const Stop &cancelled);
void indexHistoryProvenance(const Database &sql, musicdata::RecordKind kind, const musicdata::Value &body);
void recordNativeHistory(const Database &sql, musicdata::RecordKind kind, const musicdata::Value &body);
ListenPage readListens(const Database &sql, std::string_view history, unsigned limit,
    const std::optional<ListenCursor> &after);
std::vector<Holding> readHistoryEvidence(const Database &sql, std::string_view subject, std::string_view kind, unsigned limit);
LinkHeads readHistoryHeads(const Database &sql, const LinkKey &key);
AssertionHeads readHistoryHeads(const Database &sql, const AnnotationKey &key);
std::vector<std::string> readHistoryCitations(const Database &sql, std::string_view revision, unsigned limit);

}
