#pragma once

#include "domain/HistoryCounts.h"
#include "domain/CoreGraph.h"
#include "musicdata/DocumentTraversal.h"

namespace muzaiten::domain::detail {

enum class Exclusion { None, Excluded, Conflict };

struct Play {
    RowId rid, history;
    std::string id, listener, recording;
};

struct PlayComponent {
    std::vector<const Play *> members;
    std::set<std::string> targets;
    Exclusion exclusion = Exclusion::None;
    bool ambiguous = false;
    unsigned qualification = 0;
    std::string rule;
};

class HistoryCountGraph {
public:
    HistoryCountGraph(const CoreStore &core, const Database &history, AssertionTrust trust,
        const std::function<bool()> &cancelled);

    const AliasGroup &aliases(AliasRelation relation, std::string_view id);
    const Play *play(std::string_view id);
    const std::vector<std::string> &members(const Play &entry);
    const std::vector<std::string> &neighbourhood(const Play &entry);
    PlayComponent component(const Play &entry, std::string_view policy);
    ListenBinding binding(const Play &entry);
    void saveLinks();
    std::vector<std::string> seeds(bool qualifications);
    std::vector<std::string> seeds(const AliasGroup &scope, bool qualifications);
    void diagnostics(const AliasGroup &scope, std::string_view listener,
        const std::function<bool(std::string_view)> &counted, ListenCount &result);

private:
    struct Link {
        LinkKey key;
        musicdata::ViewLink state;
        std::string rule;
        std::optional<CountInertReason> inert;
    };

    struct Revision {
        RowId row;
        std::string id, origin, state, edit, rule;
        musicdata::ViewTime at;
        std::optional<musicdata::Digest> value;
    };

    bool trusted(std::string_view origin);
    std::vector<Revision> revisions(RowId key);
    std::vector<std::pair<RowId, RowId>> parents(RowId key);
    std::vector<Revision> heads(RowId key);
    Link &link(RowId key, std::string_view from, std::string_view relation, std::string_view to);
    std::vector<RowId> playLinks(std::string_view id);
    std::vector<RowId> scopeLinks(const AliasGroup &scope);
    RecordingBinding entry(const Play &entry, ListenBinding *detail = nullptr);
    Exclusion excluded(const PlayComponent &component);
    unsigned qualification(const Play &play, std::string_view policy);
    bool coherent(std::string_view edit);
    std::string scope(const Play &play);

    const CoreStore &core;
    const Database &db;
    AssertionTrust trust;
    const std::function<bool()> &cancelled;
    using Aliases = std::map<std::string, std::shared_ptr<AliasGroup>, std::less<>>;
    Aliases recordingAliases, listenerAliases;
    std::map<std::string, bool, std::less<>> origins, edits;
    std::map<std::string, std::optional<Play>, std::less<>> plays;
    using Membership = std::map<std::string, std::shared_ptr<std::vector<std::string>>, std::less<>>;
    Membership components, neighbourhoods;
    std::map<RowId, Link> links;
};

}
