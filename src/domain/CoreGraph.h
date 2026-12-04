#pragma once

#include "domain/CoreSql.h"

#include <set>

namespace muzaiten::domain::detail {

struct RevisionKey {
    musicdata::RecordKind kind;
    RowId row;
    auto operator<=>(const RevisionKey &) const = default;
};

struct RevisionTables {
    const char *revision, *parent, *head;
};
RevisionTables revisionTables(musicdata::RecordKind kind);

struct AliasSeed {
    AliasRelation relation;
    RowId member;
    auto operator<=>(const AliasSeed &) const = default;
};

struct GraphChanges {
    std::set<RevisionKey> keys;
    std::set<RevisionKey> causal;
    std::set<AliasSeed> aliases;
};

class GraphBudget {
public:
    explicit GraphBudget(const std::function<bool()> &cancelled = {},
                         std::size_t maxRows = 262144, std::size_t maxBytes = CatalogueBatch::maxBytes)
        : stop(cancelled), remainingRows(maxRows), remainingBytes(maxBytes) {}
    void step(std::size_t count = 1);
    void bytes(std::size_t count);
    musicdata::Value decode(musicdata::ByteView body);
    std::size_t byteAllowance() const { return remainingBytes; }

private:
    std::function<bool()> stop;
    std::size_t remainingRows;
    std::size_t remainingBytes;
};

struct GraphHead {
    RowId row;
    std::string id, state;
    std::optional<RowId> privateEndpoint;
    bool privateDerived;
};

struct GraphTrust {
    explicit GraphTrust(AssertionTrust trust = {}) : scope(trust.scope), origins(trust.origins.begin(), trust.origins.end()) {}
    AssertionTrust::Scope scope;
    std::set<std::string_view> origins;
    // Remove these acts before evaluating supersession.
    std::string_view ignoredLinkRule;
    std::string_view ignoredBindingRule;
    bool excludesLinkActs() const { return !ignoredLinkRule.empty() || !ignoredBindingRule.empty(); }
};

std::optional<RowId> identityRow(const Database &db, std::string_view id);
std::string publicId(const Database &db, RowId row);
bool coreCatalogueOwnerKind(std::string_view kind);
void checkIdentity(std::string_view id, std::string_view kind = {});
void checkTrust(AssertionTrust trust);
std::vector<GraphHead> keyHeads(const Database &db, RevisionKey key, const GraphTrust &trust, GraphBudget &budget);
std::vector<GraphHead> storedHeads(const Database &db, RevisionKey key, GraphBudget &budget);
musicdata::ViewLink summarize(std::span<const GraphHead> heads);
bool verifiesAuthority(std::string_view id, std::string_view identifier, std::span<const GraphHead> heads);
std::optional<RowId> exactLinkKey(const Database &db, const LinkKey &key);
LinkKey publicLinkKey(const Database &db, RowId key, GraphBudget &budget);

void reprojectAliases(const Database &db, const std::set<AliasSeed> &seeds, CoreInvalidation &scope,
    GraphBudget &budget);
CoreInvalidation reprojectGraph(const Database &db, GraphChanges &changes, GraphBudget &budget);
std::uint64_t commitFrontier(const Database &db, bool changed);

LinkHeads readLinkHeads(const Database &db, const LinkKey &key, AssertionTrust trust);
AssertionHeads readAnnotationHeads(const Database &db, const AnnotationKey &key, AssertionTrust trust);
AliasGroup readCanonical(const Database &db, AliasRelation relation, std::string_view member,
    const GraphTrust &trust, GraphBudget &budget);
bool accountOwnsSubject(const Database &db, std::string_view extension, std::string_view account,
    std::string_view subject, GraphBudget &budget);
CatalogueCommit changeUserTrust(const Database &db, std::string_view origin, UserTrust decision,
    const std::function<bool()> &cancelled);

}
