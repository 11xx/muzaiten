#pragma once

#include "app/AppPaths.h"
#include "musicdata/ClaimGraph.h"
#include "musicdata/RecordShape.h"

#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace muzaiten::domain {

enum class CoreErrorCode {
    Unopened, UnsafePath, Busy, WrongApplication, UnknownSchema, Rejected, Cancelled, Storage,
    MigrationRequired, WrongOwner, Unheld, ResourceRefused
};

struct CoreError {
    CoreErrorCode code;
    std::string detail;
};

template<class T>
using CoreResult = std::expected<T, CoreError>;

// A local directory coordinate, separate from every portable identity.
class GenerationId {
public:
    static GenerationId mint();
    static CoreResult<GenerationId> parse(std::string_view value);
    const std::string &text() const { return id; }

private:
    explicit GenerationId(std::string value) : id(std::move(value)) {}
    std::string id;
};

class CorePath {
public:
    // An explicit path, when supplied, must name the selected Core file exactly.
    static CoreResult<CorePath> checked(const AppPaths::Profile &profile, const GenerationId &generation,
        const QString &explicitFile = {});

private:
    friend class CoreStore;
    CorePath(AppPaths::Profile selected, GenerationId identifier, std::filesystem::path path)
        : profile(std::move(selected)), generation(std::move(identifier)), file(std::move(path)) {}
    AppPaths::Profile profile;
    GenerationId generation;
    std::filesystem::path file;
};

struct CatalogueRecord {
    musicdata::RecordKind kind;
    musicdata::ByteView body; // canonical CBOR map without the record name envelope
};

// Source coordinates describe a passage already selected by a catalogue caller.
// They carry attribution only. The store validates each standalone record.
struct CatalogueSource {
    musicdata::Carrier carrier;
    std::string_view origin;
    std::string_view exportGeneration;
    std::string_view playlist;
    musicdata::ValueProfile profile = musicdata::ValueProfile::Muzaiten;
};

struct CatalogueBatch {
    static constexpr std::size_t maxRecords = 8192;
    static constexpr std::size_t maxBytes = 32 * 1024 * 1024;
    static constexpr std::size_t maxRecordBytes = 1024 * 1024;

    CatalogueSource source;
    std::span<const CatalogueRecord> records;
};

struct CoreInstallation {
    std::string localGeneration;
    std::string listener;
    std::string writerOrigin;
    std::uint64_t frontier;
};

struct EntityTarget {
    std::string id;
    auto operator<=>(const EntityTarget &) const = default;
};

struct LiteralTarget {
    std::string text;
    auto operator<=>(const LiteralTarget &) const = default;
};

struct LinkKey {
    std::string from, relation;
    std::variant<EntityTarget, LiteralTarget> to;
    auto operator<=>(const LinkKey &) const = default;
};

struct AnnotationKey {
    std::string listener, subject, kind;
    auto operator<=>(const AnnotationKey &) const = default;
};

struct AssertionTrust {
    enum class Scope { Installation, All, Selected };
    Scope scope = Scope::Installation;
    std::span<const std::string> origins; // selected origins, empty selects none
};

enum class ParentIssue { CrossKey, Cycle };
struct AssertionDiagnostic {
    ParentIssue issue;
    std::string child, parent;
    auto operator<=>(const AssertionDiagnostic &) const = default;
};

struct AssertionHeads {
    std::vector<std::string> ids;
    std::vector<AssertionDiagnostic> diagnostics;
};

using musicdata::LinkState;
struct LinkHeads {
    AssertionHeads heads;
    LinkState state = LinkState::Inactive;
    bool negative = false;
};

enum class AliasRelation { SameAs, SameListener };
enum class AliasInertReason { Negative, Conflicted, Contradicted, NoCanonical };
struct InertAlias {
    LinkKey key;
    AliasInertReason reason;
    auto operator<=>(const InertAlias &) const = default;
};

struct AliasGroup {
    std::string canonical;
    std::vector<std::string> members;
    std::vector<InertAlias> inert;
};

struct AliasMember {
    AliasRelation relation;
    std::string id;
    auto operator<=>(const AliasMember &) const = default;
};

struct OriginTrustChange {
    std::string origin;
    bool trusted;
};

struct CoreInvalidation {
    std::vector<LinkKey> links;
    std::vector<AnnotationKey> annotations;
    std::vector<AliasMember> aliases;
    std::optional<OriginTrustChange> trust;
};

struct CatalogueCommit {
    std::uint64_t frontier;
    bool changed;
    CoreInvalidation invalidation;
};

enum class UserTrust { Grant, Revoke };

struct Holding {
    std::optional<std::string> id;   // anonymous extensions have no portable ID
    std::string kind;               // actual kind, including inline "track" and "ext"
    musicdata::Bytes body;
    std::optional<std::string> release; // owning release for a held track
};

enum class CoreOpen { ReadSnapshot, WriteExisting, Initialize };

// Thread-confined connection. A ReadSnapshot pins one committed SQLite read
// transaction for its lifetime. Cancellation callbacks must not re-enter it.
class CoreStore {
public:
    static CoreResult<CoreStore> open(const CorePath &path, CoreOpen mode);
    ~CoreStore();
    CoreStore(CoreStore &&) noexcept;
    CoreStore &operator=(CoreStore &&) noexcept;

    CoreResult<CoreInstallation> installation() const;
    CoreResult<bool> hasOwnOriginTrust(std::string_view origin) const;
    CoreResult<std::optional<Holding>> find(std::string_view id) const;
    CoreResult<std::vector<Holding>> evidenceFor(std::string_view subject, std::string_view kind,
        unsigned limit) const;
    CoreResult<std::vector<Holding>> extensionsAbout(std::string_view subject, unsigned limit) const;

    CoreResult<LinkHeads> linkHeads(const LinkKey &key, AssertionTrust trust = {}) const;
    CoreResult<AssertionHeads> annotationHeads(const AnnotationKey &key, AssertionTrust trust = {}) const;
    CoreResult<AliasGroup> canonical(AliasRelation relation, std::string_view member,
        AssertionTrust trust = {}) const;

    // Accepts forwarded records. The caller of setUserTrust has already
    // obtained local authority to change the installation's user basis.
    CoreResult<CatalogueCommit> accept(const CatalogueBatch &batch,
        const std::function<bool()> &cancelled = {});
    CoreResult<CatalogueCommit> setUserTrust(std::string_view origin, UserTrust decision,
        const std::function<bool()> &cancelled = {});

private:
    struct Connection;
    explicit CoreStore(std::unique_ptr<Connection> connection);
    std::unique_ptr<Connection> db;
};

}
