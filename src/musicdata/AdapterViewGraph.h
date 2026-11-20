#pragma once

#include "AdapterDatabase.h"
#include "ClaimGraph.h"
#include "TransformIO.h"

#include <map>
#include <set>

namespace muzaiten::musicdata {

struct ViewTrust {
    // An absent set admits all origins. An empty set admits none.
    std::optional<std::set<std::string, std::less<>>> origins;
    bool admits(std::string_view origin) const { return !origins || origins->contains(origin); }
};

struct AssertionKey {
    RecordKind record;
    std::array<std::string_view, 3> fields;
    auto operator<=>(const AssertionKey &) const = default;
};

AssertionKey concreteAssertionKey(RecordKind kind, const Value &body);
std::string_view subjectAliasRelation(std::string_view subject);

struct ViewTime {
    bool nonnegative;
    std::uint64_t order;

    static ViewTime read(const Value *value);
    auto operator<=>(const ViewTime &) const = default;
};

struct ViewRevision {
    AssertionKey key;
    std::string_view id, origin, state, edit, privateEndpoint, rule;
    ViewTime at;
    bool privateDerived, withheld;
    std::optional<Digest> value;
    std::optional<std::uint64_t> score;
};

enum class LinkState { Inactive, Candidate, Rejected, Accepted, Conflicted };
struct ViewDiagnostic {
    std::string_view rule, id, parent;
    auto operator<=>(const ViewDiagnostic &) const = default;
};

struct ViewLink {
    LinkState state = LinkState::Inactive;
    bool negative = false;
};

using ViewIds = std::pmr::vector<std::string_view>;
using ViewRevisions = std::pmr::vector<std::size_t>;

// The caller owns the transaction. Both lazy lookups and scans use the same
// connection and only active holdings participate in view decisions.
class ViewHoldings {
public:
    ViewHoldings(AdapterDatabase &db, TransformContext &context);
    std::optional<std::pair<RecordKind, Value>> find(std::string_view id);
    std::optional<Value> findEntity(std::string_view id, bool acceptedTrackObservations = false);
    bool indexed() const { return version > 1; }
    void scanAnchor(RecordKind kind, std::string_view anchor, const std::function<void(const Value &)> &visit);
    bool isHeldExtension(std::string_view id);
    void scan(RecordKind kind, const std::function<void(const Value &)> &visit,
        const AssertionKey *key = nullptr);

private:
    AdapterDatabase &db;
    TransformContext &context;
    sqlite3_int64 version;
    AdapterQuery byId, extension, trackOwner;
};

class ViewAliases {
public:
    explicit ViewAliases(std::pmr::memory_resource *memory);
    std::string_view canon(std::string_view id) const;
    // A standalone subject has no stored component.
    std::span<const std::string_view> component(std::string_view id) const;
    std::span<const std::string_view> beforeDissolution(std::string_view id) const;
    std::string_view dissolution(std::string_view a, std::string_view b) const;
    bool connectedBeforeDissolution(std::string_view a, std::string_view b) const;

private:
    friend class AdapterViewGraph;
    std::pmr::map<std::string_view, std::string_view> roots, canonical, dissolved;
    std::pmr::map<std::string_view, ViewIds> members;
};

// Load the record families needed for a view, then resolve the joined graph
// once. Revision indexes are stable for the lifetime of the graph.
class AdapterViewGraph {
public:
    AdapterViewGraph(ViewHoldings &holdings, TransformContext &context, const ViewTrust &trust);
    void loadCatalogueComponent(std::string_view subject);
    void loadAssertions(RecordKind kind, const AssertionKey *key = nullptr);
    std::string_view retain(std::string_view text);
    void rememberListen(std::string_view id, std::string_view history);
    void rememberHistory(std::string_view id, std::string_view listener);
    void resolve(bool diagnostics = false);

    const ViewRevision &revision(std::size_t index) const { return revisions[index]; }
    std::span<const std::size_t> heads(const AssertionKey &key) const;
    std::span<const ViewDiagnostic> diagnostics() const { return diagnosticRows; }
    ViewLink link(const AssertionKey &key) const;
    bool linkEffective(const AssertionKey &key);
    std::string_view inertReason(const AssertionKey &key);
    bool coherentEdit(std::string_view edit) const;
    std::span<const ClaimArc> effectiveParents(std::size_t child) const;

    auto links(std::string_view relation) const { return linksByRelation.equal_range(relation); }
    auto annotations(std::string_view subject, std::string_view kind) const
    {
        return annotationsBySubject.equal_range({subject, kind});
    }
    std::span<const std::size_t> keyedRevisions(const AssertionKey &key) const;
    ViewRevisions editRevisions(std::string_view edit) const;
    std::pmr::set<std::string_view> pendingAnnotationParents() const;

    const ViewAliases &aliases(std::string_view relation);
    const ViewAliases &subjectAliases(std::string_view subject);
    std::string_view listenerOf(std::string_view listen);
    bool less(std::size_t a, std::size_t b) const;
    std::size_t representative(const ViewRevisions &group) const;
    std::pmr::vector<ViewRevisions> logicalHeads(const ViewRevisions &groupRevisions,
        const ViewRevisions &keyHeads) const;

private:
    void addRevision(RecordKind kind, const Value &body);
    void collapseEdits(bool report);
    ViewAliases buildAliases(std::string_view relation);
    std::string_view listenScope(const AssertionKey &key);
    bool qualifiesAsAuthority(std::string_view id, const AssertionKey &key) const;

    struct KeyState {
        explicit KeyState(std::pmr::memory_resource *memory) : revisions(memory), heads(memory) {}
        ViewRevisions revisions, heads;
        ViewLink link;
    };

    ViewHoldings &holdings;
    TransformContext &context;
    RetainedBudget *memory;
    const ViewTrust &trust;
    std::pmr::set<std::pmr::string, std::less<>> strings;
    std::pmr::map<std::string_view, std::size_t> byId;
    std::pmr::vector<ViewRevision> revisions;
    std::pmr::vector<std::pair<std::size_t, std::string_view>> namedParents;
    std::pmr::vector<ClaimArc> effective;
    std::pmr::vector<ViewDiagnostic> diagnosticRows;
    std::pmr::map<AssertionKey, KeyState> keys;
    std::pmr::multimap<std::string_view, const AssertionKey *> linksByRelation;
    std::pmr::multimap<std::pair<std::string_view, std::string_view>, const AssertionKey *> annotationsBySubject;
    std::pmr::set<std::string_view> coherentEdits;
    std::pmr::map<std::string_view, std::string_view> histories, listens;
    std::optional<ViewAliases> entities, listeners, plays;
};

}
