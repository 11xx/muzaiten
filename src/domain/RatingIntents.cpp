#include "domain/RatingIntentsSql.h"

#include "domain/CoreViewsInternal.h"
#include "core/ScanReadWitness.h"
#include "domain/FilePlacementsSql.h"
#include "domain/binding/BindingWriter.h"
#include "musicdata/ReaderRules.h"

#include <QtEndian>

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <map>
#include <limits>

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
            c.version,c.recording,c.evidence,c.archive,c.archive_size,
            NOT EXISTS(SELECT 1 FROM ops_file_root_unavailable u WHERE u.root=root.root),
            w.file_device,w.file_inode,w.ctime_seconds,w.ctime_nanoseconds,
            c.byte_size,c.mtime_seconds,c.mtime_nanoseconds,w.whole
            FROM ops_file_placement p JOIN ops_file_root root ON root.root=p.root
            LEFT JOIN ops_file_capture c ON c.file_rid=p.file_rid
            LEFT JOIN ops_binding_content w ON w.file_rid=c.file_rid AND w.version=c.version
            WHERE p.file_rid=?1)", file), found(row.next()) {}

    bool present() const { return found && row.integer(1) && row.integer(10); }
    bool captured() const { return present() && !row.integer(2) && row.integer(0) == row.integer(5); }
    RowId version() const { return row.integer(0); }
    std::string_view recording() const { return row.text(6); }
    std::string_view evidence() const { return found ? row.text(7) : std::string_view{}; }
    std::optional<ScanReadWitness> native() const
    {
        if (!found || row.null(17)) return {};
        return readNativeCapture(row, 11, {row.integer(15), row.integer(16), static_cast<int>(row.integer(17))});
    }

    Bytes witness() const
    {
        const auto coordinates = native();
        if (!coordinates) return {};
        return encodeRatingWitness(*coordinates);
    }

    std::optional<std::string> content() const
    {
        return row.null(18) ? std::nullopt : std::optional(std::string(row.text(18)));
    }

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
    Query prior(db, R"(SELECT a.listener,i.binding,COALESCE(i.delivered_native,i.native),i.disposition
        FROM ops_rating_intent i JOIN ops_rating_act a ON a.edit=i.edit
        WHERE i.file_rid=?1 ORDER BY i.intent DESC)", file);
    while (prior.next()) {
        budget.step();
        if (!std::ranges::binary_search(listeners.members, prior.text(0))) continue;
        if (!std::ranges::equal(prior.bytes(1), binding) || !std::ranges::equal(prior.bytes(2), capture.witness())
            || (prior.integer(3) != static_cast<RowId>(State::Pending)
                && prior.integer(3) != static_cast<RowId>(State::Matching)
                && prior.integer(3) != static_cast<RowId>(State::Published)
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
    std::optional<std::string> content;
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
    if (!row.next() || row.text(3) != installation.localGeneration || row.text(4) != databasePath(db)
        || !checkBindingInstallation(db))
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
        act.installation.frontier, *capture.native(), act.score, capture.content()};
}

IntentCut activeIntent(const Database &db, RowId intent)
{
    Query row(db, "SELECT edit FROM ops_rating_intent WHERE intent=?1", intent);
    if (!row.next()) fail(CoreErrorCode::Unheld, "Unknown rating intent");
    CoreView view(db, {});
    return activeFile(db, view, activeAct(db, view, row.text(0)), intent);
}

}

musicdata::Bytes encodeRatingWitness(const ScanReadWitness &witness)
{
    const auto bytes = witnessBytes(witness);
    return {bytes.begin(), bytes.end()};
}

bool localRatingInstallation(const Database &db)
{
    return checkBindingInstallation(db);
}

std::optional<ScanReadWitness> readNativeCapture(const Query &row, int offset, ScanFileSignature signature)
{
    for (int column = offset; column != offset + 4; ++column)
        if (row.null(column)) return {};
    const auto coordinate = [&](int column) {
        const auto text = row.text(column);
        std::uint64_t value;
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
        if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size())
            fail(CoreErrorCode::Storage, "Invalid native file capture coordinate");
        return value;
    };
    const auto nanoseconds = row.integer(offset + 3);
    if (nanoseconds < 0 || nanoseconds >= 1000000000)
        fail(CoreErrorCode::Storage, "Invalid native file capture timestamp");
    return ScanReadWitness{signature, coordinate(offset), coordinate(offset + 1),
        row.integer(offset + 2), static_cast<int>(nanoseconds)};
}

void checkLocalRatingSelection(const Database &db, const RatingSelection &selected, const AliasGroup &subjects,
    const std::function<bool()> &cancelled)
{
    const auto file = identityRow(db, selected.file);
    if (!file) staleClaim();
    FileContext capture(db, *file);
    if (!capture.captured() || capture.version() != selected.version || capture.recording() != selected.recording
        || (selected.selectedSource && (capture.native() != selected.selectedSource
            || scanPathWitness(capture.path()) != selected.selectedSource)))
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
    if (act.empty() && !localRatingInstallation(db)) return {};
    const auto sql = act.empty() ? R"(SELECT i.intent,f.public_id,i.disposition,i.attempt,i.edit
        FROM ops_rating_intent i JOIN identity f ON f.rid=i.file_rid
        WHERE i.disposition=0 AND i.intent>?2 AND NOT EXISTS (
            SELECT 1 FROM ops_rating_publication p WHERE p.intent=i.intent) ORDER BY i.intent LIMIT ?3)"
        : R"(SELECT i.intent,f.public_id,i.disposition,i.attempt,i.edit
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
                if (checked != rows.text(4)) {
                    checked = rows.text(4);
                    actBasis.reset();
                    actBasis = activeAct(db, view, checked);
                }
                if (!actBasis) staleClaim();
                (void)activeFile(db, view, *actBasis, rows.integer(0));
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

std::vector<RatingReviewRow> readRatingReview(const Database &db, std::optional<RowId> before)
{
    Query rows(db, R"(SELECT i.intent,f.public_id,i.disposition,i.attempt,a.recording,a.edit,a.score,i.file_rid
        FROM ops_rating_intent i JOIN ops_rating_act a ON a.edit=i.edit JOIN identity f ON f.rid=i.file_rid
        WHERE i.intent<?1 AND a.installation=?2 AND a.generation=?3 ORDER BY i.intent DESC LIMIT 32)",
        before.value_or(std::numeric_limits<RowId>::max()), databasePath(db), readInstallation(db).localGeneration);
    std::vector<RatingReviewRow> result;
    if (!localRatingInstallation(db)) return result;
    CoreView view(db, {});
    while (rows.next()) {
        FileContext capture(db, rows.integer(7));
        auto &item = result.emplace_back(RatingReviewRow{
            {rows.integer(0), std::string(rows.text(1)), static_cast<State>(rows.integer(2))},
            rows.null(3) ? std::nullopt : std::optional(std::string(rows.text(3))),
            capture.found ? capture.path() : std::string{},
            std::string(rows.text(4)), std::string(rows.text(5)),
            rows.null(6) ? std::nullopt : std::optional(static_cast<int>(rows.integer(6))), {}, {}, false, {}, {}});
        if (capture.captured()) {
            item.version = capture.version();
            const auto metadata = capture.metadata(view.budget);
            item.title = metadata.tags.value(QStringLiteral("TITLE")).value(0);
            const auto observed = observeFileRating(metadata);
            item.observed = observed.value;
            using Observation = FileRatingObservation::State;
            item.observedMissing = observed.state == Observation::Missing;
            switch (observed.state) {
            case Observation::Scoped: item.observation = QStringLiteral("Partial stream evidence"); break;
            case Observation::Ambiguous: item.observation = QStringLiteral("Conflicting rating tags"); break;
            case Observation::Invalid: item.observation = QStringLiteral("Invalid rating tag"); break;
            case Observation::Unsupported: item.observation = QStringLiteral("Unknown rating format"); break;
            case Observation::Exact:
            case Observation::Missing: break;
            }
        }
        if (item.target.state == State::Pending) {
            try {
                (void)activeFile(db, view, activeAct(db, view, item.edit), item.target.id);
            } catch (const Failure &error) {
                if (error.error.code != CoreErrorCode::StaleRevision) throw;
                item.target.state = State::Stale;
            }
        }
    }
    return result;
}

void changeRatingIntent(const Database &db, const ChangeRatingIntent &change, std::string_view attempt)
{
    Query row(db, R"(SELECT i.disposition,i.attempt,a.generation,a.installation,i.edit,i.file_rid FROM ops_rating_intent i
        JOIN ops_rating_act a ON a.edit=i.edit WHERE i.intent=?1)", change.intent);
    if (!row.next()) fail(CoreErrorCode::Unheld, "Unknown rating intent");
    const auto prior = row.null(1) ? std::nullopt : std::optional(row.text(1));
    if (prior != change.previousAttempt || row.text(2) != readInstallation(db).localGeneration || row.text(3) != databasePath(db)
        || !checkBindingInstallation(db))
        staleClaim();
    using Action = ChangeRatingIntent::Action;
    const auto previous = static_cast<State>(row.integer(0));
    if (previous == State::Matching || previous == State::Published || previous == State::ExternalConflict
        || previous == State::Superseded || (change.action == Action::Claim && previous != State::Pending))
        staleClaim();
    if (change.action == Action::Cancel) {
        write(db, "UPDATE ops_rating_intent SET disposition=?2,attempt=NULL,claimed_frontier=NULL WHERE intent=?1",
            change.intent, static_cast<RowId>(State::Cancelled));
        return;
    }
    if (Query(db, "SELECT 1 FROM ops_rating_publication WHERE intent=?1 AND settled=0", change.intent).next())
        staleClaim();
    if (change.action == Action::Apply) {
        CoreView view(db, {});
        const auto act = activeAct(db, view, row.text(4));
        const auto file = row.integer(5);
        const auto id = publicId(db, file);
        const auto source = std::ranges::lower_bound(act.files, id, {}, &RecordingSource::id);
        const FileContext capture(db, file);
        if (source == act.files.end() || source->id != id || change.observedVersion != capture.version()
            || targetState(db, view, file, *source, act.recordings, capture, true) != State::Pending)
            staleClaim();
        const auto basis = bindingBasis(source->bindings);
        const auto witness = capture.witness();
        write(db, R"(UPDATE ops_rating_intent SET disposition=0,version=?2,evidence=?3,binding=?4,
            native=?5,attempt=NULL,claimed_frontier=NULL WHERE intent=?1)", change.intent, capture.version(),
            capture.evidence(), ByteView(basis), ByteView(witness));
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
    return {intent, std::string(attempt), cut.generation, cut.file, cut.path, cut.evidence, cut.version,
        static_cast<std::uint64_t>(row.integer(0)), cut.witness, cut.score, cut.content};
}

}
