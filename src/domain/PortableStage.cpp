#include "domain/PortableStage.h"

#include "musicdata/Framing.h"
#include "musicdata/ReaderRules.h"

#include <algorithm>

namespace muzaiten::domain::detail {
namespace {

using namespace musicdata;
using enum RecordKind;

constexpr auto stagingSchema = R"sql(
    CREATE TABLE incoming(
        position INTEGER PRIMARY KEY, segment INTEGER NOT NULL, section INTEGER NOT NULL,
        kind INTEGER NOT NULL, id TEXT NOT NULL, owner TEXT NOT NULL, body BLOB NOT NULL
    );
    CREATE INDEX incoming_kind ON incoming(kind,position);
    CREATE INDEX incoming_segment ON incoming(segment,kind);
    CREATE INDEX incoming_owner ON incoming(kind,owner,position);
    CREATE INDEX incoming_identity ON incoming(id,position);
    CREATE INDEX incoming_section ON incoming(section,position);
    CREATE TABLE meanings(id TEXT PRIMARY KEY, digest BLOB NOT NULL) WITHOUT ROWID;
    CREATE TABLE segments(segment INTEGER PRIMARY KEY, digest BLOB NOT NULL UNIQUE);
)sql";

std::string_view ownerOf(RecordKind kind, const Value &body)
{
    if (kind == Link) return textMember(body, "from");
    if (kind == Annotation || kind == Evidence) return textMember(body, "subject");
    if (kind == History || kind == Listen || kind == Ext) return {};
    if (kind == Header || kind == Section) return textMember(body, "playlist");
    return textMember(body, "id");
}

}

PortableStage::PortableStage(const ImportPortable &command, const PortableStop &stop)
try {
    staging.exec("PRAGMA page_size=4096; PRAGMA max_page_count=131072");
    staging.exec(stagingSchema);
    format = readPortableInput(command.file, command.ancestors, *this, stop).carrier;
    flush();
} catch (const BundleChainError &error) {
    const auto code = error.cause == "MLB-CHAIN" ? CoreErrorCode::InvalidAncestry
        : error.cause == "FRAME-IO" ? CoreErrorCode::Storage : CoreErrorCode::Rejected;
    fail(code, error.cause);
} catch (const CodecError &error) {
    const std::string_view rule(error.what());
    if (rule == "RESOURCE-REFUSED") fail(CoreErrorCode::ResourceRefused, error.what());
    if (rule == "CANCELLED") fail(CoreErrorCode::Cancelled, error.what());
    if (rule == "FRAME-IO") fail(CoreErrorCode::Storage, error.what());
    throw;
} catch (const std::bad_alloc &) {
    fail(CoreErrorCode::ResourceRefused, "Portable import exceeds its staging memory limit");
}

PortableStage::PortableStage(const VerifiedRead &read, std::uint64_t scratchBytes,
    const std::filesystem::path &scratchFile)
    : ownCheckpoint(true), staging(scratchFile, true)
{
    if (scratchBytes < 64 * 1024)
        fail(CoreErrorCode::ResourceRefused, "Checkpoint restore scratch limit is too small");
    // An incomplete stage is discarded without opening the destination pair.
    staging.exec("PRAGMA journal_mode=OFF; PRAGMA synchronous=OFF; PRAGMA cache_size=-8192; PRAGMA temp_store=FILE");
    const auto pages = scratchBytes / pragma(staging, "PRAGMA page_size");
    staging.exec(("PRAGMA max_page_count=" + std::to_string(pages)).c_str());
    staging.exec(stagingSchema);
    read(*this);
    flush();
}

void PortableStage::begin(Carrier carrier)
{
    format = carrier;
    ++segment;
    section = 0;
}

void PortableStage::charge(std::size_t size)
{
    // A published checkpoint has passed its reader, so the stage admits every
    // record the reader does. Records bound for a store meet its limit there.
    if (ownCheckpoint && size > maxFrameBytes)
        fail(CoreErrorCode::ResourceRefused, "Checkpoint restore record exceeds the admission byte limit");
    if (!ownCheckpoint && (size > CatalogueBatch::maxRecordBytes || position >= 1'000'000))
        fail(CoreErrorCode::ResourceRefused, "Portable import exceeds its staging record limit");
    if (count == CatalogueBatch::maxRecords || size > CatalogueBatch::maxBytes - bytes) flush();
    if (!batch) batch.emplace(staging);
    ++count;
    bytes += size;
}

void PortableStage::record(Carrier carrier, RecordKind kind, const Value &body, ByteView raw)
{
    if (kind == Trailer) return;
    auto encoded = encodeRecord(body);
    charge(std::max(raw.size(), encoded.size()));
    ++position;
    if (kind == Section || (kind == Header && carrier == Carrier::Mzt)) section = position;
    write(staging, "INSERT INTO incoming VALUES(?1,?2,?3,?4,?5,?6,?7)", position, segment, section,
        static_cast<RowId>(kind), textMember(body, "id"), ownerOf(kind, body), ByteView(encoded));
}

void PortableStage::finish(const Digest &digest)
{
    charge(digest.size());
    write(staging, "INSERT INTO segments VALUES(?1,?2)", segment, ByteView(digest));
    tip = digest;
}

void PortableStage::historyMeaning(std::string_view id, const Digest &meaning)
{
    charge(id.size() + meaning.size());
    Query held(staging, "SELECT digest FROM meanings WHERE id=?1", id);
    if (held.next()) {
        requireRule(std::ranges::equal(held.bytes(0), meaning), "HISTORY-IDENTITY");
    } else {
        write(staging, "INSERT INTO meanings VALUES(?1,?2)", id, ByteView(meaning));
    }
}

void PortableStage::flush()
{
    if (!batch) return;
    batch->commit();
    batch.reset();
    count = bytes = 0;
}

}
