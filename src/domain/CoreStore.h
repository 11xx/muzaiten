#pragma once

#include "app/AppPaths.h"
#include "musicdata/RecordShape.h"

#include <expected>
#include <filesystem>
#include <functional>
#include <optional>

namespace muzaiten::domain {

enum class CoreErrorCode {
    Unopened, UnsafePath, Busy, WrongApplication, UnknownSchema, Rejected, Cancelled, Storage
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

struct CatalogueCommit {
    std::uint64_t frontier;
    bool changed;
};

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

    CoreResult<CatalogueCommit> accept(const CatalogueBatch &batch,
        const std::function<bool()> &cancelled = {});

private:
    struct Connection;
    explicit CoreStore(std::unique_ptr<Connection> connection);
    std::unique_ptr<Connection> db;
};

}
