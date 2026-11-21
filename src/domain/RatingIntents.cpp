#include "domain/RatingIntentsSql.h"

#include "domain/CoreViewsInternal.h"
#include "domain/FilePlacementsSql.h"
#include "musicdata/ReaderRules.h"

#include <QtEndian>

#include <algorithm>
#include <array>
#include <bit>
#include <map>

namespace muzaiten::domain::detail {
namespace {

using namespace musicdata;
using State = RatingIntentState;

auto witnessBytes(const ScanReadWitness &witness)
{
    const auto signedBits = [](std::int64_t n) { return std::bit_cast<std::uint64_t>(n); };
    const std::array values{signedBits(witness.signature.size), signedBits(witness.signature.mtimeSeconds),
        static_cast<std::uint64_t>(*witness.signature.mtimeNanoseconds), witness.device, witness.inode,
        signedBits(witness.ctimeSeconds), static_cast<std::uint64_t>(witness.ctimeNanoseconds)};
    std::array<std::uint8_t, sizeof values> buffer;
    for (std::size_t i = 0; i < values.size(); ++i)
        qToBigEndian(values[i], buffer.data() + i * sizeof(std::uint64_t));
    return buffer;
}

Value strings(std::span<const std::string> items)
{
    Value::Array values;
    for (const auto &item : items) values.push_back(Value{item});
    return Value{std::move(values)};
}

Bytes groupBasis(const AliasGroup &listeners, const AliasGroup &recordings)
{
    Value::Array basis;
    basis.push_back(strings(listeners.members));
    basis.push_back(strings(recordings.members));
    return encodeRecord(Value{std::move(basis)});
}

Bytes bindingBasis(std::span<const SourceBinding> bindings)
{
    Value::Array values;
    for (const auto &binding : bindings) {
        Value::Array row;
        row.push_back(Value{binding.target});
        row.push_back(strings(binding.links));
        row.push_back(strings(binding.playsRecording));
        row.push_back(Value{binding.release.value_or("")});
        values.push_back(Value{std::move(row)});
    }
    return encodeRecord(Value{std::move(values)});
}

struct FileContext {
    explicit FileContext(const Database &db, RowId file)
        : row(db, R"(SELECT p.version,p.present,p.pending,root.absolute_path,p.relative_path,
            c.version,c.recording,c.evidence,c.archive,c.archive_size,w.native,
            NOT EXISTS(SELECT 1 FROM ops_file_root_unavailable u WHERE u.root=root.root)
            FROM ops_file_placement p JOIN ops_file_root root ON root.root=p.root
            LEFT JOIN ops_file_capture c ON c.file_rid=p.file_rid
            LEFT JOIN ops_file_read_witness w ON w.file_rid=c.file_rid AND w.version=c.version
            WHERE p.file_rid=?1)", file), found(row.next()) {}

    bool present() const { return found && row.integer(1) && row.integer(11); }
    bool captured() const { return present() && !row.integer(2) && row.integer(0) == row.integer(5); }
    RowId version() const { return row.integer(0); }
    std::string_view recording() const { return row.text(6); }
    std::string_view evidence() const { return found ? row.text(7) : std::string_view{}; }
    ByteView witness() const { return found ? row.bytes(10) : ByteView{}; }

    std::string path() const
    {
        std::string path(row.text(3));
        if (path != "/") path += '/';
        path += row.text(4);
        return path;
    }

    MetadataBlob::FullMetadata metadata(GraphBudget &budget) const
    {
        const auto raw = row.bytes(8);
        budget.bytes(raw.size() + static_cast<std::size_t>(row.integer(9)));
        const auto archive = MetadataBlob::decodeChecked(QByteArray::fromRawData(
            reinterpret_cast<const char *>(raw.data()), static_cast<qsizetype>(raw.size())),
            row.integer(9), 256 * 1024);
        if (!archive) fail(CoreErrorCode::Storage, "Invalid current file archive");
        return *archive;
    }

    Query row;
    bool found;
};

State bindingState(const Database &db, CoreView &view, RowId file, const RecordingSource &source,
    const AliasGroup &recordings)
{
    Query other(db, R"(SELECT to_term,state FROM link_key
        WHERE from_rid=?1 AND relation='file-of' AND state IN (2,3,4))", file);
    bool rejected = false;
    while (other.next()) {
        view.budget.step();
        const auto state = static_cast<LinkState>(other.integer(1));
        if (state == LinkState::Rejected) {
            rejected = true;
            continue;
        }
        if (state == LinkState::Conflicted
            || std::ranges::none_of(source.bindings, [&](const auto &binding) { return binding.target == other.text(0); }))
            return State::BindingConflict;
    }
    if (source.bindings.empty()) return rejected ? State::Ineligible : State::Candidate;
    std::optional<std::string_view> edition;
    for (const auto &binding : source.bindings) {
        if (prefix(binding.target) != "track") continue;
        if (!binding.release || (edition && *edition != *binding.release))
            return State::BindingConflict;
        edition = *binding.release;
        Query plays(db, R"(SELECT k.to_term,k.state FROM identity i JOIN link_key k ON k.from_rid=i.rid
            WHERE i.public_id=?1 AND k.relation='plays-recording' AND k.state IN (3,4))", binding.target);
        while (plays.next()) {
            view.budget.step();
            if (plays.integer(1) == static_cast<RowId>(LinkState::Conflicted)
                || !std::ranges::binary_search(recordings.members, plays.text(0)))
                return State::BindingConflict;
        }
    }
    return State::Pending;
}

State targetState(const Database &db, CoreView &view, RowId file, const RecordingSource &source,
    const AliasGroup &recordings, const FileContext &capture, bool selected)
{
    const auto binding = bindingState(db, view, file, source, recordings);
    if (binding != State::Pending) return binding;
    if (capture.found && !capture.present()) return State::Offline;
    if (!capture.captured() || capture.witness().empty()) return State::CaptureRequired;
    if (!std::ranges::binary_search(recordings.members, capture.recording())) return State::BindingConflict;
    const auto metadata = capture.metadata(view.budget);
    const auto rating = observeFileRating(metadata);
    if (!metadata.rawRatingFields || rating.state == FileRatingObservation::State::Scoped)
        return State::Unsupported;
    if (!selected && (rating.state == FileRatingObservation::State::Ambiguous
        || rating.state == FileRatingObservation::State::Invalid || rating.state == FileRatingObservation::State::Unsupported))
        return State::NeedsApply;
    return State::Pending;
}

State overwriteState(const Database &db, RowId file, const AliasGroup &listeners,
    const FileContext &capture, ByteView binding, bool previousRating, bool selected, GraphBudget &budget)
{
    Query prior(db, R"(SELECT a.listener,i.binding,i.native,i.disposition
        FROM ops_rating_intent i JOIN ops_rating_act a ON a.edit=i.edit
        WHERE i.file_rid=?1 ORDER BY i.intent DESC)", file);
    while (prior.next()) {
        budget.step();
        if (!std::ranges::binary_search(listeners.members, prior.text(0))) continue;
        if (!std::ranges::equal(prior.bytes(1), binding) || !std::ranges::equal(prior.bytes(2), capture.witness())
            || (prior.integer(3) != static_cast<RowId>(State::Pending)
                && prior.integer(3) != static_cast<RowId>(State::Cancelled)
                && prior.integer(3) != static_cast<RowId>(State::Superseded)))
            return State::NeedsApply;
        return State::Pending;
    }
    return previousRating && !selected ? State::NeedsApply : State::Pending;
}

[[noreturn]] void staleClaim()
{
    fail(CoreErrorCode::StaleRevision, "Rating intent no longer matches its local authorization");
}

struct IntentCut {
    std::string generation, file, path, evidence;
    RowId version;
    std::uint64_t frontier;
    ScanReadWitness witness;
    std::optional<unsigned> score;
};

std::string_view databasePath(const Database &db)
{
    return sqlite3_db_filename(db.get(), "main");
}

struct RatingAuthorization {
    CoreInstallation installation;
    AliasGroup recordings;
    std::optional<unsigned> score;
    std::vector<RecordingSource> files;
};

RatingAuthorization activeAct(const Database &db, CoreView &view, std::string_view edit)
{
    const auto installation = readInstallation(db);
    Query row(db, R"(SELECT listener,recording,score,generation,installation,basis,revisions
        FROM ops_rating_act WHERE edit=?1)", edit);
    if (!row.next() || row.text(3) != installation.localGeneration || row.text(4) != databasePath(db))
        staleClaim();
    const auto &recordings = view.sourceGroup(row.text(1));
    const auto listeners = readCanonical(db, AliasRelation::SameListener, row.text(0), GraphTrust{}, view.budget);
    if (!std::ranges::equal(groupBasis(listeners, recordings), row.bytes(5))) staleClaim();
    const auto ratings = view.annotations(row.text(0), row.text(1), "rating/1");
    std::vector<std::string> heads;
    for (const auto &head : ratings.heads) heads.push_back(head.id);
    std::ranges::sort(heads);
    if (ratings.conflict() || !ratings.current || heads.empty()
        || !std::ranges::equal(encodeRecord(strings(heads)), row.bytes(6)))
        staleClaim();

    // The first revision of a local edit carries the grouping citations.
    // At least one originally cited acceptance must still support each edge.
    Query lostBasis(db, R"(SELECT 1 FROM cites c
        JOIN link l ON l.rid=c.cited_rid
        JOIN link_key k ON k.k=l.k
        LEFT JOIN link_head h ON h.k=l.k AND h.rid=l.rid
        WHERE c.revision_rid=?1 AND l.state='accepted' AND k.relation IN ('same-as','same-listener')
        GROUP BY l.k,k.state HAVING k.state<>?2 OR count(h.rid)=0 LIMIT 1)",
        *identityRow(db, heads.front()), static_cast<RowId>(LinkState::Accepted));
    if (lostBasis.next()) staleClaim();

    auto files = view.ratingFiles(row.text(1));
    return {installation, recordings,
        row.null(2) ? std::nullopt : std::optional(static_cast<unsigned>(row.integer(2))), std::move(files)};
}

IntentCut activeFile(const Database &db, CoreView &view, const RatingAuthorization &act, RowId intent)
{
    Query row(db, R"(SELECT file_rid,version,evidence,binding,native,disposition
        FROM ops_rating_intent WHERE intent=?1)", intent);
    if (!row.next()) fail(CoreErrorCode::Unheld, "Unknown rating intent");
    if (row.integer(5) != static_cast<RowId>(State::Pending)) staleClaim();

    const auto fileRow = row.integer(0);
    FileContext capture(db, fileRow);
    if (!capture.captured() || capture.version() != row.integer(1) || capture.evidence() != row.text(2)
        || !std::ranges::equal(capture.witness(), row.bytes(4)))
        staleClaim();

    const auto file = publicId(db, fileRow);
    const auto source = std::ranges::lower_bound(act.files, file, {}, &RecordingSource::id);
    if (source == act.files.end() || source->id != file
        || bindingState(db, view, fileRow, *source, act.recordings) != State::Pending
        || !std::ranges::equal(bindingBasis(source->bindings), row.bytes(3)))
        staleClaim();
    return {act.installation.localGeneration, file, capture.path(), std::string(capture.evidence()), capture.version(),
        act.installation.frontier, decodeFileWitness(capture.witness()), act.score};
}

IntentCut activeIntent(const Database &db, RowId intent)
{
    Query row(db, "SELECT edit FROM ops_rating_intent WHERE intent=?1", intent);
    if (!row.next()) fail(CoreErrorCode::Unheld, "Unknown rating intent");
    CoreView view(db, {});
    return activeFile(db, view, activeAct(db, view, row.text(0)), intent);
}

}

ScanReadWitness decodeFileWitness(ByteView bytes)
{
    if (bytes.size() != 56) fail(CoreErrorCode::Storage, "Invalid native file capture witness");
    const auto read = [&](unsigned index) { return qFromBigEndian<std::uint64_t>(bytes.data() + index * 8); };
    const auto signedAt = [&](unsigned index) { return std::bit_cast<std::int64_t>(read(index)); };
    if (signedAt(0) < 0 || read(2) >= 1000000000 || read(6) >= 1000000000)
        fail(CoreErrorCode::Storage, "Invalid native file capture signature");
    return {{signedAt(0), signedAt(1), static_cast<int>(read(2))},
        read(3), read(4), signedAt(5), static_cast<int>(read(6))};
}

void keepFileWitness(const Database &db, RowId file, RowId version, const ScanReadWitness &witness)
{
    const auto bytes = witnessBytes(witness);
    write(db, R"(INSERT INTO ops_file_read_witness VALUES(?1,?2,?3)
        ON CONFLICT(file_rid) DO UPDATE SET version=excluded.version,native=excluded.native)",
        file, version, ByteView(bytes));
}

void checkLocalRatingSelection(const Database &db, const RatingSelection &selected, const AliasGroup &subjects,
    const std::function<bool()> &cancelled)
{
    const auto file = identityRow(db, selected.file);
    if (!file) staleClaim();
    FileContext capture(db, *file);
    if (!capture.captured() || capture.version() != selected.version || capture.recording() != selected.recording)
        staleClaim();
    CoreView view(db, {{}, cancelled});
    const auto files = view.ratingFiles(selected.recording);
    const auto source = std::ranges::find(files, selected.file, &RecordingSource::id);
    if (source == files.end() || bindingState(db, view, *file, *source, subjects) != State::Pending)
        staleClaim();
}

std::optional<RatingSelection> selectFileRating(const Database &db, std::string_view path)
{
    checkScanPath(path, true);
    for (auto slash = path.rfind('/'); slash != path.npos; slash = slash ? path.rfind('/', slash - 1) : path.npos) {
        Query file(db, R"(SELECT p.file_rid,i.public_id FROM ops_file_root root
            JOIN ops_file_placement p ON p.root=root.root JOIN identity i ON i.rid=p.file_rid
            WHERE root.absolute_path=?1 AND p.relative_path=?2)", path.substr(0, slash ? slash : 1),
            path.substr(slash + 1));
        if (!file.next()) continue;
        const auto fileRow = file.integer(0);
        FileContext capture(db, fileRow);
        if (!capture.captured()) return {};
        CoreView view(db, {});
        const auto &recordings = view.sourceGroup(capture.recording());
        const auto files = view.ratingFiles(capture.recording());
        const auto source = std::ranges::find(files, file.text(1), &RecordingSource::id);
        if (source == files.end() || bindingState(db, view, fileRow, *source, recordings) != State::Pending)
            return {};
        return RatingSelection{readInstallation(db).listener, std::string(capture.recording()),
            std::string(file.text(1)), capture.version(), observeFileRating(capture.metadata(view.budget)).value};
    }
    return {};
}

std::vector<RatingTargetDecision> keepRatingIntents(const Database &db, std::string_view act,
    const EditAnnotation &edit, const RatingSelection &selected, const AliasGroup &listeners, const AliasGroup &subjects,
    bool previousRating, std::span<const std::string> revisions, const std::function<bool()> &cancelled)
{
    CoreView view(db, {{}, cancelled});
    const auto files = view.ratingFiles(edit.subject);
    if (files.size() > CatalogueBatch::maxRecords)
        fail(CoreErrorCode::ResourceRefused, "Rating intent fanout exceeds the record limit");
    const auto installation = readInstallation(db);
    const auto score = std::get<RatingEdit>(edit.value).score;
    const auto basis = groupBasis(listeners, subjects);
    const auto original = encodeRecord(strings(revisions));
    write(db, "INSERT INTO ops_rating_act VALUES(?1,?2,?3,?4,?5,?6,?7,?8)",
        act, edit.listener, edit.subject, score ? std::optional(static_cast<RowId>(*score)) : std::nullopt,
        installation.localGeneration, databasePath(db), ByteView(basis), ByteView(original));

    std::vector<RatingTargetDecision> decisions;
    for (const auto &source : files) {
        view.budget.step();
        const auto file = *identityRow(db, source.id);
        FileContext capture(db, file);
        const auto binding = bindingBasis(source.bindings);
        const auto native = capture.witness();
        auto state = targetState(db, view, file, source, subjects, capture, source.id == selected.file);
        if (state == State::Pending)
            state = overwriteState(db, file, listeners, capture, binding, previousRating,
                source.id == selected.file, view.budget);

        for (const auto &listener : listeners.members) {
            view.budget.step();
            write(db, R"(UPDATE ops_rating_intent SET disposition=?3,attempt=NULL,claimed_frontier=NULL
                WHERE file_rid=?1 AND disposition=0 AND EXISTS (
                    SELECT 1 FROM ops_rating_act a WHERE a.edit=ops_rating_intent.edit AND a.listener=?2))",
                file, listener, static_cast<RowId>(State::Superseded));
        }
        write(db, R"(INSERT INTO ops_rating_intent(edit,file_rid,disposition,version,evidence,binding,native)
            VALUES(?1,?2,?3,?4,?5,?6,?7))", act, file, static_cast<RowId>(state),
            capture.found ? std::optional(capture.version()) : std::nullopt,
            capture.evidence().empty() ? std::nullopt : std::optional(capture.evidence()), ByteView(binding),
            native.empty() ? std::nullopt : std::optional(native));
        decisions.push_back({db.inserted(), source.id, state});
    }
    return decisions;
}

std::vector<RatingIntentStatus> readRatingIntents(const Database &db, std::string_view act, RowId after, unsigned limit)
{
    const auto sql = act.empty() ? R"(SELECT i.intent,f.public_id,i.disposition,i.attempt,i.claimed_frontier,i.edit
        FROM ops_rating_intent i JOIN identity f ON f.rid=i.file_rid
        WHERE i.disposition=0 AND i.intent>?2 ORDER BY i.intent LIMIT ?3)"
        : R"(SELECT i.intent,f.public_id,i.disposition,i.attempt,i.claimed_frontier,i.edit
        FROM ops_rating_intent i JOIN identity f ON f.rid=i.file_rid
        WHERE i.edit=?1 AND i.intent>?2 ORDER BY i.intent LIMIT ?3)";
    Query rows(db, sql, act, after, limit);
    std::vector<RatingIntentStatus> results;
    CoreView view(db, {});
    std::optional<RatingAuthorization> actBasis;
    std::string checked;
    while (rows.next()) {
        auto state = static_cast<State>(rows.integer(2));
        if (state == State::Pending) {
            try {
                if (checked != rows.text(5)) {
                    checked = rows.text(5);
                    actBasis.reset();
                    actBasis = activeAct(db, view, checked);
                }
                if (!actBasis) staleClaim();
                const auto cut = activeFile(db, view, *actBasis, rows.integer(0));
                if (!rows.null(4) && cut.frontier != static_cast<std::uint64_t>(rows.integer(4)))
                    state = State::Stale;
            } catch (const Failure &error) {
                if (error.error.code != CoreErrorCode::StaleRevision) throw;
                state = State::Stale;
            }
        }
        results.push_back({{rows.integer(0), std::string(rows.text(1)), state},
            rows.null(3) ? std::nullopt : std::optional(std::string(rows.text(3)))});
    }
    return results;
}

void changeRatingIntent(const Database &db, const ChangeRatingIntent &change, std::string_view attempt)
{
    Query row(db, R"(SELECT i.disposition,i.attempt,a.generation,a.installation FROM ops_rating_intent i
        JOIN ops_rating_act a ON a.edit=i.edit WHERE i.intent=?1)", change.intent);
    if (!row.next()) fail(CoreErrorCode::Unheld, "Unknown rating intent");
    const auto prior = row.null(1) ? std::nullopt : std::optional(row.text(1));
    if (row.integer(0) != static_cast<RowId>(State::Pending) || prior != change.previousAttempt
        || row.text(2) != readInstallation(db).localGeneration || row.text(3) != databasePath(db))
        staleClaim();
    if (change.action == ChangeRatingIntent::Action::Cancel) {
        write(db, "UPDATE ops_rating_intent SET disposition=?2,attempt=NULL,claimed_frontier=NULL WHERE intent=?1",
            change.intent, static_cast<RowId>(State::Cancelled));
        return;
    }
    const auto cut = activeIntent(db, change.intent);
    write(db, "UPDATE ops_rating_intent SET attempt=?2,claimed_frontier=?3 WHERE intent=?1",
        change.intent, attempt, static_cast<RowId>(cut.frontier));
}

RatingMirrorClaim readRatingClaim(const Database &db, RowId intent, std::string_view attempt)
{
    Query row(db, "SELECT claimed_frontier FROM ops_rating_intent WHERE intent=?1 AND attempt=?2", intent, attempt);
    if (!row.next() || row.null(0)) staleClaim();
    const auto cut = activeIntent(db, intent);
    if (cut.frontier != static_cast<std::uint64_t>(row.integer(0))) staleClaim();
    return {intent, std::string(attempt), cut.generation, cut.file, cut.path, cut.evidence, cut.version,
        cut.frontier, cut.witness, cut.score};
}

}
