#include "domain/SourceIndexWriter.h"

#include "core/AllocatorTuning.h"
#include "core/StartupTiming.h"
#include "domain/CatalogueChanges.h"
#include "domain/CoreSchema.h"
#include "domain/CoreViewsInternal.h"
#include "domain/binding/BindingWriter.h"
#include "domain/binding/LocalFileBinding.h"
#include "domain/binding/PlayedRecordings.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/Utf8.h"
#include "projections/MappedProjection.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <sys/stat.h>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace muzaiten::domain {

namespace {

constexpr std::uint64_t fnv1a64(std::string_view text) noexcept
{
    std::uint64_t hash = 14695981039346656037ULL;
    for (const unsigned char ch : text) {
        hash ^= ch;
        hash *= 1099511628211ULL;
    }
    return hash;
}

[[noreturn]] void invalidProjection()
{
    detail::fail(CoreErrorCode::Storage, "Invalid persisted source group");
}

class SourceGroupCursor {
public:
    explicit SourceGroupCursor(musicdata::ByteView input) : bytes(input) {}

    std::size_t readArrayCount()
    {
        const auto [major, arg] = readHead();
        if (major != 4 || arg > bytes.size() - offset) invalidProjection();
        return static_cast<std::size_t>(arg);
    }

    std::string_view readText()
    {
        const auto [major, arg] = readHead();
        if (major != 3 || arg > bytes.size() - offset) invalidProjection();
        const std::size_t len = static_cast<std::size_t>(arg);
        const std::string_view view(reinterpret_cast<const char *>(bytes.data() + offset), len);
        offset += len;
        if (!musicdata::validUtf8(view)) invalidProjection();
        return view;
    }

    std::optional<std::string_view> readOptionalText()
    {
        if (offset >= bytes.size()) invalidProjection();
        if (bytes[offset] == 0xf6) {
            ++offset;
            return std::nullopt;
        }
        return readText();
    }

    bool readBool()
    {
        if (offset >= bytes.size()) invalidProjection();
        const std::uint8_t byte = bytes[offset++];
        if (byte == 0xf4) return false;
        if (byte == 0xf5) return true;
        invalidProjection();
    }

    std::uint64_t readUint64()
    {
        const auto [major, arg] = readHead();
        if (major != 0) invalidProjection();
        return arg;
    }

    void checkEnd() const
    {
        if (offset != bytes.size()) invalidProjection();
    }

private:
    std::pair<unsigned, std::uint64_t> readHead()
    {
        if (offset >= bytes.size()) invalidProjection();
        const std::uint8_t initial = bytes[offset++];
        const unsigned major = initial >> 5;
        const unsigned extra = initial & 31;
        if (major == 7) invalidProjection();
        if (extra < 24) return {major, extra};
        if (extra > 27) invalidProjection();
        constexpr std::uint64_t minimum[]{24, 256, 65536, std::uint64_t{1} << 32};
        const unsigned width = extra - 24;
        const std::size_t count = std::size_t{1} << width;
        if (count > bytes.size() - offset) invalidProjection();
        std::uint64_t value = 0;
        for (std::size_t i = 0; i < count; ++i)
            value = (value << 8) | bytes[offset++];
        if (value < minimum[width]) invalidProjection();
        return {major, value};
    }

    musicdata::ByteView bytes;
    std::size_t offset = 0;
};

template<class OnMember>
void validateSourceGroup(std::string_view canonical, musicdata::ByteView bytes, OnMember &&onMember)
{
    SourceGroupCursor cursor(bytes);
    if (cursor.readArrayCount() != 2) invalidProjection();

    const std::size_t memberCount = cursor.readArrayCount();
    std::string_view prevMember;
    bool hasPrevMember = false;
    bool sawCanonical = false;
    for (std::size_t i = 0; i < memberCount; ++i) {
        const auto member = cursor.readText();
        if (hasPrevMember && prevMember > member) invalidProjection();
        if (musicdata::prefix(member) != "recording") invalidProjection();
        if (member == canonical) sawCanonical = true;
        prevMember = member;
        hasPrevMember = true;
        onMember(member);
    }
    if (!sawCanonical) invalidProjection();

    const std::size_t sourceCount = cursor.readArrayCount();
    if (sourceCount == 0) invalidProjection();
    std::string_view prevSourceId;
    bool hasPrevSource = false;
    for (std::size_t i = 0; i < sourceCount; ++i) {
        if (cursor.readArrayCount() != 3) invalidProjection();
        const auto id = cursor.readText();
        if (hasPrevSource && prevSourceId >= id) invalidProjection();
        prevSourceId = id;
        hasPrevSource = true;

        const bool file = musicdata::prefix(id) == "file";
        if (file) {
            const std::size_t addrCount = cursor.readArrayCount();
            if (addrCount != 1 && addrCount != 3) invalidProjection();
            (void)cursor.readText();
            if (addrCount == 3) {
                const bool present = cursor.readBool();
                const std::uint64_t root = cursor.readUint64();
                if (!std::in_range<detail::RowId>(root)) invalidProjection();
                if (root == 0 && !present) invalidProjection();
            }
        } else {
            if (musicdata::prefix(id) != "listing") invalidProjection();
            if (cursor.readArrayCount() != 4) invalidProjection();
            (void)cursor.readText();
            (void)cursor.readText();
            (void)cursor.readBool();
            (void)cursor.readOptionalText();
        }

        const std::size_t bindingCount = cursor.readArrayCount();
        if (bindingCount == 0) invalidProjection();
        for (std::size_t b = 0; b < bindingCount; ++b) {
            if (cursor.readArrayCount() != 4) invalidProjection();
            (void)cursor.readText();
            const std::size_t linksCount = cursor.readArrayCount();
            for (std::size_t l = 0; l < linksCount; ++l) (void)cursor.readText();
            const std::size_t playsCount = cursor.readArrayCount();
            for (std::size_t p = 0; p < playsCount; ++p) (void)cursor.readText();
            (void)cursor.readOptionalText();
        }
    }
    cursor.checkEnd();
}

IndexedRecordingSources decodeSourceGroupDirect(std::string_view canonical, musicdata::ByteView bytes)
{
    SourceGroupCursor cursor(bytes);
    if (cursor.readArrayCount() != 2) invalidProjection();

    const std::size_t memberCount = cursor.readArrayCount();
    IndexedRecordingSources entry{std::string(canonical), {}, {}};
    entry.members.reserve(memberCount);
    bool sawCanonical = false;
    for (std::size_t i = 0; i < memberCount; ++i) {
        const auto member = cursor.readText();
        if (!entry.members.empty() && entry.members.back() > member) invalidProjection();
        if (member == canonical) sawCanonical = true;
        entry.members.emplace_back(member);
    }
    if (!sawCanonical) invalidProjection();

    const std::size_t sourceCount = cursor.readArrayCount();
    if (sourceCount == 0) invalidProjection();
    entry.sources.reserve(sourceCount);
    for (std::size_t i = 0; i < sourceCount; ++i) {
        if (cursor.readArrayCount() != 3) invalidProjection();
        const auto id = cursor.readText();
        if (!entry.sources.empty() && entry.sources.back().accepted.id >= id) invalidProjection();
        const bool file = musicdata::prefix(id) == "file";
        IndexedSource indexed{{std::string(id), RecordingSourceKind::File, true, {}}, LocalSourceAddress{}};
        if (file) {
            const std::size_t addrCount = cursor.readArrayCount();
            if (addrCount != 1 && addrCount != 3) invalidProjection();
            LocalSourceAddress local{std::string(cursor.readText())};
            if (addrCount == 3) {
                const bool present = cursor.readBool();
                const std::uint64_t root = cursor.readUint64();
                if (!std::in_range<detail::RowId>(root)) invalidProjection();
                local.managedPresent = present;
                local.scanRoot = static_cast<detail::RowId>(root);
                if (local.scanRoot == 0 && local.managedPresent != true) invalidProjection();
            }
            indexed.address = std::move(local);
        } else {
            if (musicdata::prefix(indexed.accepted.id) != "listing") invalidProjection();
            if (cursor.readArrayCount() != 4) invalidProjection();
            std::string service(cursor.readText());
            std::string key(cursor.readText());
            const bool accountScoped = cursor.readBool();
            const auto instance = cursor.readOptionalText();
            indexed.accepted.kind = RecordingSourceKind::Listing;
            indexed.accepted.privateSource = accountScoped;
            indexed.address = ListingSourceAddress{
                std::move(service), std::move(key), accountScoped,
                instance ? std::optional<std::string>(*instance) : std::nullopt};
        }

        const std::size_t bindingCount = cursor.readArrayCount();
        if (bindingCount == 0) invalidProjection();
        indexed.accepted.bindings.reserve(bindingCount);
        for (std::size_t b = 0; b < bindingCount; ++b) {
            if (cursor.readArrayCount() != 4) invalidProjection();
            std::string target(cursor.readText());
            const std::size_t linksCount = cursor.readArrayCount();
            std::vector<std::string> links;
            links.reserve(linksCount);
            for (std::size_t l = 0; l < linksCount; ++l) links.emplace_back(cursor.readText());
            const std::size_t playsCount = cursor.readArrayCount();
            std::vector<std::string> plays;
            plays.reserve(playsCount);
            for (std::size_t p = 0; p < playsCount; ++p) plays.emplace_back(cursor.readText());
            const auto release = cursor.readOptionalText();
            indexed.accepted.bindings.push_back({
                std::move(target), std::move(links), std::move(plays),
                release ? std::optional<std::string>(*release) : std::nullopt});
        }
        entry.sources.push_back(std::move(indexed));
    }
    cursor.checkEnd();
    return entry;
}

} // namespace

struct SourceIndex::Data {
    using Entry = std::shared_ptr<const IndexedRecordingSources>;
    using Shard = std::map<std::string, Entry, std::less<>>;

    struct Base {
        struct GroupSlot {
            std::uint64_t canonicalOffset = 0;
            std::uint64_t bodyOffset = 0;
            std::uint32_t canonicalSize = 0;
            std::uint32_t bodySize = 0;
        };
        static_assert(std::is_trivially_copyable_v<GroupSlot> && sizeof(GroupSlot) == 24);
        struct MemberEntry {
            std::uint64_t hash = 0;
            std::uint64_t textOffset = 0;
            std::uint32_t textSize = 0;
            std::uint32_t groupIndex = 0;
        };
        static_assert(std::is_trivially_copyable_v<MemberEntry> && sizeof(MemberEntry) == 24);

        static constexpr std::array<char, 8> kMagic = {'M', 'Z', 'T', 'S', 'R', 'C', '\0', '\0'};
        static constexpr std::uint32_t kFormatVersion = 1;
        enum SectionId : std::uint32_t {
            SecStrings = 1,
            SecBlobs = 2,
            SecGroups = 3,
            SecMembers = 4,
        };

        std::shared_ptr<const projections::MappedSnapshot> mapped;
        std::vector<char> strings;
        std::vector<std::uint8_t> blobs;
        std::vector<GroupSlot> groups;
        std::vector<MemberEntry> members;
        // Ownership is read in the same snapshot as the source groups, including
        // when the groups themselves come from the mapped cache.
        std::map<std::string, ListingObservationOwner, std::less<>> listingOwners;
        bool listingOwnersRead = false;

        std::span<const char> stringsView;
        std::span<const std::uint8_t> blobsView;
        std::span<const GroupSlot> groupsView;
        std::span<const MemberEntry> membersView;

        void bindHeap() noexcept
        {
            mapped.reset();
            stringsView = strings;
            blobsView = blobs;
            groupsView = groups;
            membersView = members;
        }

        bool bindMapped(std::shared_ptr<const projections::MappedSnapshot> snapshot) noexcept
        {
            if (!snapshot) return false;
            const auto s = snapshot->sectionAs<char>(SecStrings);
            const auto b = snapshot->sectionAs<std::uint8_t>(SecBlobs);
            const auto g = snapshot->sectionAs<GroupSlot>(SecGroups);
            const auto m = snapshot->sectionAs<MemberEntry>(SecMembers);
            if (!s || !b || !g || !m) return false;
            mapped = std::move(snapshot);
            stringsView = *s;
            blobsView = *b;
            groupsView = *g;
            membersView = *m;
            std::vector<char>().swap(strings);
            std::vector<std::uint8_t>().swap(blobs);
            std::vector<GroupSlot>().swap(groups);
            std::vector<MemberEntry>().swap(members);
            return true;
        }

        static constexpr std::size_t cacheStripes = 64;
        static constexpr std::size_t hotRingSize = 8;
        struct CacheStripe {
            std::mutex mutex;
            std::unordered_map<std::uint32_t, std::weak_ptr<const IndexedRecordingSources>> weak;
            std::array<Entry, hotRingSize> hot{};
            std::size_t hotCursor = 0;
        };
        mutable std::array<CacheStripe, cacheStripes> stripes;

        std::string_view stringAt(std::uint64_t offset, std::uint32_t size) const
        {
            if (offset > stringsView.size() || size > stringsView.size() - offset) invalidProjection();
            return {stringsView.data() + offset, size};
        }

        musicdata::ByteView blobAt(std::uint64_t offset, std::uint32_t size) const
        {
            if (offset > blobsView.size() || size > blobsView.size() - offset) invalidProjection();
            return {blobsView.data() + offset, size};
        }

        std::optional<std::uint32_t> lookupGroup(std::string_view recording) const
        {
            if (membersView.empty()) return std::nullopt;
            const std::uint64_t targetHash = fnv1a64(recording);
            auto it = std::lower_bound(membersView.begin(), membersView.end(), targetHash,
                [](const MemberEntry &entry, std::uint64_t hash) { return entry.hash < hash; });
            while (it != membersView.end() && it->hash == targetHash) {
                const auto candidate = stringAt(it->textOffset, it->textSize);
                if (candidate == recording) return it->groupIndex;
                if (candidate > recording) break;
                ++it;
            }
            return std::nullopt;
        }

        Entry resolveGroup(std::uint32_t groupIndex) const
        {
            if (groupIndex >= groupsView.size()) invalidProjection();
            auto &stripe = stripes[groupIndex % cacheStripes];
            {
                std::scoped_lock lock(stripe.mutex);
                if (const auto it = stripe.weak.find(groupIndex); it != stripe.weak.end()) {
                    if (auto live = it->second.lock()) return live;
                }
            }
            const auto &slot = groupsView[groupIndex];
            auto group = decodeSourceGroupDirect(stringAt(slot.canonicalOffset, slot.canonicalSize),
                blobAt(slot.bodyOffset, slot.bodySize));
            if (listingOwnersRead) {
                for (auto &source : group.sources) {
                    auto *listing = std::get_if<ListingSourceAddress>(&source.address);
                    if (!listing || !listing->accountScoped) continue;
                    listing->ownerRead = true;
                    if (const auto it = listingOwners.find(source.accepted.id); it != listingOwners.end())
                        listing->owner = it->second;
                }
            }
            auto fresh = std::make_shared<const IndexedRecordingSources>(std::move(group));
            std::scoped_lock lock(stripe.mutex);
            if (const auto it = stripe.weak.find(groupIndex); it != stripe.weak.end()) {
                if (auto live = it->second.lock()) return live;
            }
            if (stripe.weak.size() >= 64) {
                std::erase_if(stripe.weak, [](const auto &kv) { return kv.second.expired(); });
            }
            stripe.weak.insert_or_assign(groupIndex, fresh);
            stripe.hot[stripe.hotCursor++ % hotRingSize] = fresh;
            return fresh;
        }
    };

    static constexpr std::size_t shardCount = 256;
    static std::size_t shardFor(std::string_view id)
    {
        return std::hash<std::string_view>{}(id) % shardCount;
    }

    std::uint64_t revision = 0;
    std::shared_ptr<const Base> base;
    std::array<std::shared_ptr<const Shard>, shardCount> overlays;
    std::shared_ptr<const std::set<std::int64_t>> unavailableRoots;
};

std::shared_ptr<const IndexedRecordingSources> SourceIndex::find(std::string_view recording) const
{
    if (const auto &overlay = data->overlays[Data::shardFor(recording)]) {
        if (const auto entry = overlay->find(recording); entry != overlay->end()) {
            return entry->second;
        }
    }
    if (data->base) {
        if (const auto group = data->base->lookupGroup(recording)) {
            return data->base->resolveGroup(*group);
        }
    }
    return {};
}

std::uint64_t SourceIndex::revision() const { return data->revision; }

bool SourceIndex::rootAvailable(std::int64_t root) const
{
    return root == 0 || !data->unavailableRoots->contains(root);
}

namespace detail {
namespace {

using namespace musicdata;

void checkCancelled(const std::function<bool()> &cancelled)
{
    if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Source index update cancelled");
}

// Work back from changed original endpoints. Alias invalidations include
// members of both sides of any split, including the former canonical ID.
class AffectedRecordings {
public:
    AffectedRecordings(const Database &database, const std::function<bool()> &stop)
        : db(database), cancelled(stop) {}

    void target(std::string_view id)
    {
        checkCancelled(cancelled);
        const auto kind = prefix(id);
        if (kind == "recording") {
            ids.emplace(id);
        } else if (kind == "track") {
            const auto row = identityRow(db, id);
            if (!row) return;
            Query canonical(db, "SELECT canon_rid FROM alias WHERE relation='same-as' AND member_rid=?1", *row);
            const auto root = canonical.next() ? canonical.integer(0) : *row;
            if (!tracks.insert(root).second) return;

            Query recordings(db, R"(SELECT i.public_id FROM (
                SELECT ?1 AS rid UNION SELECT member_rid FROM alias WHERE relation='same-as' AND canon_rid=?1
            ) AS member CROSS JOIN link_key k ON k.from_rid=member.rid
            JOIN identity i ON i.rid=k.to_rid WHERE k.relation='plays-recording' AND k.state=?2)",
                root, static_cast<RowId>(LinkState::Accepted));
            while (recordings.next()) {
                checkCancelled(cancelled);
                ids.emplace(recordings.text(0));
            }
        }
    }

    void listing(std::string_view id)
    {
        Query rows(db, R"(SELECT k.to_term FROM identity i CROSS JOIN link_key k ON k.from_rid=i.rid
            WHERE i.public_id=?1 AND k.relation='listing-of' AND k.state=?2)",
            id, static_cast<RowId>(LinkState::Accepted));
        while (rows.next()) target(rows.text(0));
    }

    std::set<std::string, std::less<>> ids;

private:
    const Database &db;
    std::function<bool()> cancelled;
    std::set<RowId> tracks;
};

bool bindingLink(std::string_view relation)
{
    return relation == "plays-recording" || relation == "listing-of" || relation == "file-of";
}

// A scan gives a moved file a recording and a track of its own. They step back
// behind the song that the file was before, as long as the move holds and
// nothing but the scan stands behind them.
struct SteppedBack {
    std::string recording;
    std::optional<std::string> track;

    bool contains(std::string_view target) const { return target == recording || track == target; }
};

// What one projection has found out about moved files. Each file is met again
// under every recording that it is bound to.
struct MovedFiles {
    std::optional<PlayedRecordings> played;
    std::unordered_map<RowId, std::optional<SteppedBack>> own;
};

std::optional<SteppedBack> steppedBack(const Database &db, std::string_view file, MovedFiles &files)
{
    Query own(db, R"(SELECT c.file_rid,c.recording,c.track FROM identity i
        JOIN ops_file_capture c ON c.file_rid=i.rid WHERE i.public_id=?1
            AND EXISTS (SELECT 1 FROM ops_binding_source s WHERE s.file_rid=i.rid AND s.rule=?2))",
        file, binding::localMoveRule);
    if (!own.next()) return {};
    const auto rid = own.integer(0);
    const auto [known, added] = files.own.try_emplace(rid);
    if (!added) return known->second;
    SteppedBack result{std::string(own.text(1)),
        own.null(2) ? std::nullopt : std::optional(std::string(own.text(2)))};
    Query moved(db, R"(SELECT s.target,s.digest FROM ops_binding_source s
        JOIN ops_file_capture c ON c.file_rid=s.file_rid AND c.evidence=s.capture_evidence
        JOIN link_key k ON k.from_rid=s.file_rid AND k.relation='file-of' AND k.to_term=s.target
        WHERE s.file_rid=?1 AND s.rule=?2 AND k.state=3)", rid, binding::localMoveRule);
    std::optional<SourceProof> content;
    bool holds = false;
    while (!holds && moved.next()) {
        if (prefix(moved.text(0)) != "recording" || moved.text(0) == result.recording) continue;
        if (!content) content = currentSourceProof(db, rid);
        holds = content->matches(moved.text(1));
    }
    if (!holds) return {};
    const auto track = result.track ? std::optional<std::string_view>(*result.track) : std::nullopt;
    if (!provisionalScannerRecording(db, rid, result.recording, track)
        || (track && !provisionalScannerTrack(db, rid, *track, result.recording)))
        return {};
    if (!files.played) files.played.emplace(db);
    if (files.played->contains(result.recording)) return {};
    return known->second = std::move(result);
}

std::vector<IndexedSource> indexedSources(const Database &db, CoreView &view, std::string_view recording,
    bool scannerManaged, bool bindingManaged, bool adHocManaged, MovedFiles &moved)
{
    std::vector<IndexedSource> result;
    for (auto &accepted : view.recordingSources(recording)) {
        const auto held = view.entity(accepted.id);
        if (!held) fail(CoreErrorCode::Storage, "Accepted source body is missing");
        IndexedSource source{std::move(accepted), LocalSourceAddress{}};
        if (source.accepted.kind == RecordingSourceKind::File) {
            LocalSourceAddress address{std::string(textMember(*held, "locator"))};
            if (scannerManaged) {
                Query placement(db, R"(SELECT p.present=1 AND c.file_rid IS NOT NULL
                    AND p.byte_size=c.byte_size AND p.mtime_seconds=c.mtime_seconds
                    AND (c.observed_at=0 OR (p.pending=0 AND p.mtime_nanoseconds IS c.mtime_nanoseconds))
                    AND NOT EXISTS (SELECT 1 FROM ops_file_failure f WHERE f.file_rid=p.file_rid
                        AND f.version=p.version), r.absolute_path,p.relative_path,p.root
                    FROM identity i JOIN ops_file_placement p ON p.file_rid=i.rid
                    JOIN ops_file_root r ON r.root=p.root LEFT JOIN ops_file_capture c ON c.file_rid=i.rid
                    WHERE i.public_id=?1)", source.accepted.id);
                if (placement.next()) {
                    const auto root = placement.text(1);
                    address.locator = std::string(root);
                    if (root != "/") address.locator += '/';
                    address.locator += placement.text(2);
                    address.managedPresent = placement.integer(0) != 0;
                    address.scanRoot = placement.integer(3);
                    if (bindingManaged && address.managedPresent == true) {
                        // A checked move or restore uses the admitted capture. Independent
                        // file-to-track and file-to-recording decisions keep their own scope.
                        Query checked(db, R"(SELECT s.target,s.digest,i.rid,EXISTS (
                                SELECT 1 FROM ops_file_capture c WHERE c.file_rid=i.rid AND c.evidence=s.capture_evidence
                            ) FROM identity i JOIN ops_binding_source s ON s.file_rid=i.rid
                            JOIN link_key k ON k.from_rid=i.rid AND k.relation='file-of' AND k.to_term=s.target
                            WHERE i.public_id=?1 AND NOT EXISTS (
                                SELECT 1 FROM link_head h JOIN link l ON l.rid=h.rid
                                WHERE h.k=k.k AND l.state='accepted'
                                    AND NOT EXISTS (SELECT 1 FROM ops_binding_revision own WHERE own.revision=h.rid)
                            ))", source.accepted.id);
                        std::optional<SourceProof> content;
                        while (checked.next()) {
                            if (!content) content = currentSourceProof(db, checked.integer(2));
                            if (checked.integer(3) && content->matches(checked.text(1))) continue;
                            std::erase_if(source.accepted.bindings, [&](const auto &binding) {
                                return binding.target == checked.text(0);
                            });
                        }
                        if (const auto own = steppedBack(db, source.accepted.id, moved)) {
                            std::erase_if(source.accepted.bindings, [&](const auto &binding) {
                                return own->contains(binding.target);
                            });
                        }
                        if (source.accepted.bindings.empty()) continue;
                    }
                } else if (adHocManaged) {
                    Query adHoc(db, R"(SELECT a.native_path
                        FROM identity i JOIN ops_adhoc_file a ON a.file_rid=i.rid
                        WHERE i.public_id=?1)", source.accepted.id);
                    if (adHoc.next()) {
                        address.locator = std::string(adHoc.text(0));
                        address.managedPresent = true;
                        address.scanRoot = 0;
                    }
                }
            }
            source.address = std::move(address);
        } else {
            const auto *instance = get<std::string>(member(*held, "instance"));
            source.address = ListingSourceAddress{std::string(textMember(*held, "service")),
                std::string(textMember(*held, "key")), source.accepted.privateSource,
                instance ? std::optional(*instance) : std::nullopt};
        }

        result.push_back(std::move(source));
    }
    return result;
}

template<class Visit>
void project(const Database &db, const AffectedRecordings &affected,
    const std::function<bool()> &cancelled, Visit visit)
{
    const bool scannerManaged = Query(db, "SELECT 1 FROM sqlite_master WHERE name='ops_file_capture'").next();
    const bool bindingManaged = Query(db, "SELECT 1 FROM sqlite_master WHERE name='ops_binding_source'").next();
    const bool adHocManaged = Query(db, "SELECT 1 FROM sqlite_master WHERE name='ops_adhoc_file'").next();
    MovedFiles moved;
    std::set<std::string, std::less<>> visited;
    for (const auto &recording : affected.ids) {
        if (visited.contains(recording)) continue;
        CoreView view(db, {{}, cancelled});
        const auto &group = view.sourceGroup(recording);
        visited.insert(group.members.begin(), group.members.end());
        visit(group, indexedSources(db, view, recording, scannerManaged, bindingManaged, adHocManaged, moved));
    }
}

template<class... Field>
Value pack(Field... field)
{
    Value::Array array;
    array.reserve(sizeof...(Field));
    (array.emplace_back(std::move(field)), ...);
    return {std::move(array)};
}

template<class Range, class Encode>
Value::Array encodeArray(const Range &range, Encode encode)
{
    Value::Array array;
    array.reserve(range.size());
    for (const auto &item : range) array.push_back(encode(item));
    return array;
}

Value::Array strings(const std::vector<std::string> &values)
{
    return encodeArray(values, [](const auto &value) { return Value{value}; });
}

Value optionalString(const std::optional<std::string> &value)
{
    return value ? Value{*value} : Value{};
}

// A row owns one group's members and ordered sources. The concrete bindings
// keep both sets of witness IDs and the original edition coordinate.
Bytes encodeGroup(const IndexedRecordingSources &entry)
{
    auto sources = encodeArray(entry.sources, [](const IndexedSource &source) {
        auto address = std::visit([](const auto &value) {
            if constexpr (std::is_same_v<std::decay_t<decltype(value)>, LocalSourceAddress>)
                return value.managedPresent ? pack(value.locator, *value.managedPresent, static_cast<std::uint64_t>(value.scanRoot)) : pack(value.locator);
            else
                return pack(value.service, value.key, value.accountScoped, optionalString(value.instance));
        }, source.address);
        auto bindings = encodeArray(source.accepted.bindings, [](const SourceBinding &bind) {
            return pack(bind.target, strings(bind.links), strings(bind.playsRecording), optionalString(bind.release));
        });
        return pack(source.accepted.id, std::move(address), std::move(bindings));
    });
    return encodeRecord(pack(strings(entry.members), std::move(sources)));
}

IndexedRecordingSources decodeGroup(std::string_view canonical, ByteView bytes)
{
    return decodeSourceGroupDirect(canonical, bytes);
}

bool persistGroup(const Database &db, const IndexedRecordingSources &entry)
{
    write(db, R"(INSERT INTO ops_source_group VALUES(?1,?2)
        ON CONFLICT(canonical) DO UPDATE SET body=excluded.body WHERE body!=excluded.body)",
        entry.canonical, ByteView(encodeGroup(entry)));
    return sqlite3_changes(db.get()) != 0;
}

bool eraseGroup(const Database &db, std::string_view canonical)
{
    write(db, "DELETE FROM ops_source_group WHERE canonical=?1", canonical);
    return sqlite3_changes(db.get()) != 0;
}

}

void SourceIndexWriter::backfill(const Database &db, const std::function<bool()> &cancelled, bool placementsOnly)
{
    AffectedRecordings affected(db, cancelled);
    const auto sql = placementsOnly ? R"(SELECT k.to_term FROM ops_file_placement p
        CROSS JOIN link_key k ON k.from_rid=p.file_rid WHERE k.relation='file-of' AND k.state=?1)"
        : R"(SELECT DISTINCT to_term FROM link_key WHERE relation IN ('file-of','listing-of') AND state=?1)";
    Query rows(db, sql, static_cast<RowId>(LinkState::Accepted));
    while (rows.next()) affected.target(rows.text(0));
    bool changed = false;
    project(db, affected, cancelled, [&](const AliasGroup &group, std::vector<IndexedSource> sources) {
        if (!sources.empty()) changed |= persistGroup(db, {group.canonical, std::move(sources), group.members});
    });
    if (changed) db.exec("UPDATE ops_catalogue_revision SET revision=revision+1 WHERE singleton=1");
    checkCancelled(cancelled);
}

void SourceIndexWriter::rebuildMoved(const Database &db, const std::function<bool()> &cancelled)
{
    AffectedRecordings affected(db, cancelled);
    Query rows(db, R"(SELECT DISTINCT k.to_term FROM ops_binding_source s
        CROSS JOIN link_key k ON k.from_rid=s.file_rid AND k.relation='file-of' AND k.state=?1
        WHERE s.rule=?2)", static_cast<RowId>(LinkState::Accepted), binding::localMoveRule);
    bool moved = false;
    while (rows.next()) {
        affected.target(rows.text(0));
        moved = true;
    }
    project(db, affected, cancelled, [&](const AliasGroup &group, std::vector<IndexedSource> sources) {
        if (sources.empty()) eraseGroup(db, group.canonical);
        else persistGroup(db, {group.canonical, std::move(sources), group.members});
    });
    if (moved) db.exec("UPDATE ops_catalogue_revision SET revision=revision+1 WHERE singleton=1");
    checkCancelled(cancelled);
}

std::string standingRecording(const Database &db, std::int64_t file, std::string_view recording)
{
    Query moved(db, R"(SELECT s.target,i.public_id FROM ops_binding_source s JOIN identity i ON i.rid=s.file_rid
        JOIN link_key k ON k.from_rid=s.file_rid AND k.relation='file-of' AND k.to_term=s.target
        WHERE s.file_rid=?1 AND s.rule=?2 AND k.state=3 AND s.target<>?3
            AND s.target>='recording_' AND s.target<'recording`' ORDER BY s.target)",
        file, binding::localMoveRule, recording);
    const auto listed = [&](std::string_view target, std::string_view id) {
        Query canonical(db, R"(SELECT c.public_id FROM identity i JOIN alias a ON a.member_rid=i.rid
            JOIN identity c ON c.rid=a.canon_rid WHERE i.public_id=?1 AND a.relation='same-as')", target);
        const auto group = readSourceGroup(db, canonical.next() ? std::string(canonical.text(0)) : std::string(target));
        return group && std::ranges::any_of(group->sources, [&](const IndexedSource &source) {
            return source.accepted.id == id
                && std::ranges::contains(source.accepted.bindings, target, &SourceBinding::target);
        });
    };
    while (moved.next()) {
        if (listed(recording, moved.text(1))) break;
        if (listed(moved.text(0), moved.text(1))) return std::string(moved.text(0));
    }
    return std::string(recording);
}

std::optional<IndexedRecordingSources> readSourceGroup(const Database &db, std::string_view canonical)
{
    Query row(db, sourceGroupSql);
    return readSourceGroup(row, canonical);
}

std::optional<IndexedRecordingSources> readSourceGroup(Query &row, std::string_view canonical)
{
    row.bindText(1, canonical);
    std::optional<IndexedRecordingSources> group;
    if (row.next()) group = decodeGroup(canonical, row.bytes(0));
    row.reset();
    return group;
}

void visitSourceGroups(const Database &db, const std::function<void(IndexedRecordingSources)> &visit,
    const std::function<bool()> &cancelled)
{
    Query rows(db, "SELECT canonical,body FROM ops_source_group");
    while (rows.next()) {
        checkCancelled(cancelled);
        visit(decodeGroup(rows.text(0), rows.bytes(1)));
    }
}

void visitManagedLocalSourceGroups(const Database &db, const std::function<void(IndexedRecordingSources)> &visit,
    const std::function<bool()> &cancelled, const std::string *files)
{
    if (!Query(db, "SELECT 1 FROM ops_file_placement WHERE present=1 LIMIT 1").next())
        return;
    const bool hasSameAs = Query(db, "SELECT 1 FROM alias WHERE relation='same-as' LIMIT 1").next();
    // Resolve canonical source groups reachable from present captured local
    // placements so non-present bridged rows are never scanned or decoded.
    const std::string bound = std::string(R"(
        WITH bound_target(to_rid) AS (
            SELECT DISTINCT k.to_rid
            FROM )") + (files ? R"(json_each(?1) w
            CROSS JOIN ops_file_placement p ON p.file_rid=w.value
            CROSS JOIN ops_file_root r ON r.root=p.root)" : R"(ops_file_root r
            CROSS JOIN ops_file_placement p ON p.root=r.root)") + R"(
            CROSS JOIN link_key k ON k.from_rid=p.file_rid AND k.relation='file-of'
            CROSS JOIN ops_file_capture c ON c.file_rid=p.file_rid
            WHERE p.present=1 AND (p.pending=0 OR c.observed_at=0)
              AND k.state=3 AND k.to_rid IS NOT NULL
              AND c.byte_size=p.byte_size
              AND c.mtime_seconds=p.mtime_seconds
              AND (c.observed_at=0 OR c.mtime_nanoseconds IS p.mtime_nanoseconds)
              AND NOT EXISTS (SELECT 1 FROM ops_file_root_unavailable u WHERE u.root=r.root)
              AND NOT EXISTS (SELECT 1 FROM ops_file_failure f WHERE f.file_rid=p.file_rid AND f.version=p.version)
        ),)";
    std::string sql = bound + (hasSameAs ? R"(
        bound_recording(rec_rid) AS (
            SELECT b.to_rid
            FROM bound_target b
            @ identity i ON i.rid=b.to_rid
            WHERE i.public_id>='recording_' AND i.public_id<'recording`'
            UNION
            SELECT pr.to_rid
            FROM bound_target b
            LEFT JOIN alias ta ON ta.relation='same-as' AND ta.member_rid=b.to_rid
            LEFT JOIN alias tm ON tm.relation='same-as' AND tm.canon_rid=ta.canon_rid
            @ track t ON t.track_rid=COALESCE(tm.member_rid, b.to_rid)
            @ link_key pr ON pr.from_rid=t.track_rid AND pr.relation='plays-recording'
                AND pr.state=3 AND pr.to_rid IS NOT NULL
        ),
        canonical_recording(public_id) AS (
            SELECT DISTINCT i.public_id
            FROM bound_recording r
            LEFT JOIN alias ra ON ra.relation='same-as' AND ra.member_rid=r.rec_rid
            @ identity i ON i.rid=COALESCE(ra.canon_rid, r.rec_rid)
        )
        SELECT g.canonical, g.body
        FROM canonical_recording cr
        @ ops_source_group g ON g.canonical=cr.public_id
        ORDER BY g.canonical
    )" : R"(
        bound_recording(rec_rid) AS (
            SELECT b.to_rid
            FROM bound_target b
            @ identity i ON i.rid=b.to_rid
            WHERE i.public_id>='recording_' AND i.public_id<'recording`'
            UNION
            SELECT pr.to_rid
            FROM bound_target b
            @ track t ON t.track_rid=b.to_rid
            @ link_key pr ON pr.from_rid=t.track_rid AND pr.relation='plays-recording'
                AND pr.state=3 AND pr.to_rid IS NOT NULL
        )
        SELECT g.canonical, g.body
        FROM bound_recording r
        @ identity i ON i.rid=r.rec_rid
        @ ops_source_group g ON g.canonical=i.public_id
        ORDER BY g.canonical
    )");
    // Each @ is a join. A short list has to lead them: statistics of a whole
    // library can make the planner scan every link and group instead.
    const std::string_view join = files ? "CROSS JOIN" : "JOIN";
    for (auto at = sql.find('@'); at != std::string::npos; at = sql.find('@', at + join.size())) sql.replace(at, 1, join);
    Query rows(db, sql);
    if (files) rows.bindText(1, *files);
    while (rows.next()) {
        checkCancelled(cancelled);
        visit(decodeGroup(rows.text(0), rows.bytes(1)));
    }
}

void SourceIndexWriter::publish(std::shared_ptr<PublishedSources> published, const std::function<bool()> &cancelled,
    const std::string &cachePath, const std::string &dbPath)
{
    using Data = SourceIndex::Data;
    using Base = Data::Base;
    auto contents = std::make_shared<Data>();
    auto base = std::make_shared<Base>();

    const auto appendString = [&](std::string_view text) -> std::pair<std::uint64_t, std::uint32_t> {
        if (text.size() > std::numeric_limits<std::uint32_t>::max()) invalidProjection();
        const std::uint64_t off = base->strings.size();
        base->strings.insert(base->strings.end(), text.begin(), text.end());
        return {off, static_cast<std::uint32_t>(text.size())};
    };

    Transaction read(db, false);
    std::string scope, legacyScope, stamp;
    bool checkpointed = false;
    if (!cachePath.empty() && !dbPath.empty()) {
        Query meta(db, R"(SELECT printf('sources2|%s|%s|%d|%d|%d|',
            hex(local_generation),hex(writer_origin),application_id,user_version,schema_version),
            printf('%lld|%lld|%s',frontier,revision,(SELECT hex(token) FROM ops_stamp ORDER BY serial DESC LIMIT 1)),
            printf('|%s|%s|',local_generation,writer_origin)
            FROM core_meta JOIN ops_catalogue_revision USING(singleton)
            CROSS JOIN pragma_application_id CROSS JOIN pragma_user_version CROSS JOIN pragma_schema_version
            WHERE singleton=1 AND typeof(revision)='integer' AND revision>=0)");
        if (meta.next()) {
            const auto file = projections::sqliteFileStamp(dbPath);
            const char *path = sqlite3_db_filename(db.get(), "main");
            struct stat mainFile{}, wal{};
            if (!file.empty() && path && ::stat(path, &mainFile) == 0) {
                scope = meta.text(0);
                legacyScope = meta.text(2);
                stamp = scope + file + "|" + std::to_string(mainFile.st_ctim.tv_sec) + "."
                    + std::to_string(mainFile.st_ctim.tv_nsec) + "|";
                stamp.append(meta.text(1));
                // A reused WAL can change in the middle without changing its sampled ends.
                checkpointed = ::stat((std::string(path) + "-wal").c_str(), &wal) == 0 && wal.st_size == 0;
            }
        }
    }

    bool loadedFromMap = false;
    bool mappingEnabled = true;
    // A successful comparison can certify a new checkpoint without rewriting
    // the large immutable index. Bind the receipt to both the index and the
    // checkpoint. Missing, torn or stale receipts only force another scan.
    constexpr std::array<char, 8> receiptMagic{'M', 'Z', 'T', 'S', 'R', 'O', 'K', 0};
    const std::string receiptPath = cachePath + ".checked";
    std::string receipt;
    std::shared_ptr<Base> candidate;
    if (!stamp.empty()) {
        auto opened = projections::openMappedProjection(cachePath, Base::kMagic, Base::kFormatVersion,
            {.expectedStamp = {}, .verifyPayloadChecksum = true});
        mappingEnabled = opened.failure != projections::OpenFailure::DisabledByEnv;
        if (opened) {
            const auto prior = opened.snapshot->stamp();
            const auto separator = prior.find('|');
            const bool legacy = prior.starts_with("v1:") && separator != prior.npos
                && prior.substr(separator).starts_with(legacyScope);
            if ((legacy || prior.starts_with(scope)) && base->bindMapped(std::move(opened.snapshot))) {
                loadedFromMap = checkpointed && prior == stamp;
                if (!loadedFromMap && checkpointed) {
                    receipt = stamp + "|" + std::to_string(base->mapped->payloadChecksum()) + "|";
                    receipt.append(prior);
                    loadedFromMap = bool(projections::openMappedProjection(receiptPath, receiptMagic, 1,
                        {.expectedStamp = receipt, .verifyPayloadChecksum = true}));
                }
                if (!loadedFromMap) candidate = std::exchange(base, std::make_shared<Base>());
            }
        }
    }

    if (loadedFromMap) {
        StartupTiming::mark("source_index_cache_hit");
    } else {
        if (!candidate) StartupTiming::mark("source_index_cache_miss");
        const auto appendGroup = [&](std::string_view canonical, ByteView body) {
            if (body.size() > std::numeric_limits<std::uint32_t>::max()) invalidProjection();
            if (base->groups.size() >= std::numeric_limits<std::uint32_t>::max()) invalidProjection();
            const auto groupIndex = static_cast<std::uint32_t>(base->groups.size());
            const auto [canonOff, canonSize] = appendString(canonical);
            const std::uint64_t bodyOff = base->blobs.size();
            base->blobs.insert(base->blobs.end(), body.begin(), body.end());
            base->groups.push_back({canonOff, bodyOff, canonSize, static_cast<std::uint32_t>(body.size())});
            validateSourceGroup(canonical, body, [&](std::string_view member) {
                if (member == canonical) {
                    base->members.push_back({fnv1a64(member), canonOff, canonSize, groupIndex});
                } else {
                    const auto [mOff, mSize] = appendString(member);
                    base->members.push_back({fnv1a64(member), mOff, mSize, groupIndex});
                }
            });
        };

        // Queue writes, checkpoints and copies can change the file stamp without
        // changing any groups. Revision equality alone cannot distinguish forks.
        // Compare the complete projection input in this read transaction. On
        // divergence, recover the verified prefix without a second SQLite scan.
        std::size_t matched = 0;
        const auto rebuildPrefix = [&] {
            StartupTiming::mark("source_index_cache_miss");
            for (std::size_t i = 0; i < matched; ++i) {
                checkCancelled(cancelled);
                const auto &slot = candidate->groupsView[i];
                appendGroup(candidate->stringAt(slot.canonicalOffset, slot.canonicalSize),
                    candidate->blobAt(slot.bodyOffset, slot.bodySize));
            }
            candidate.reset();
        };
        Query rows(db, "SELECT canonical,body FROM ops_source_group");
        while (rows.next()) {
            checkCancelled(cancelled);
            if (rows.type(0) != SQLITE_TEXT || rows.type(1) != SQLITE_BLOB) invalidProjection();
            const auto canonical = rows.text(0);
            const auto body = rows.bytes(1);
            if (candidate) {
                if (matched < candidate->groupsView.size()) {
                    const auto &slot = candidate->groupsView[matched];
                    if (canonical == candidate->stringAt(slot.canonicalOffset, slot.canonicalSize)
                        && std::ranges::equal(body, candidate->blobAt(slot.bodyOffset, slot.bodySize))) {
                        ++matched;
                        continue;
                    }
                }
                rebuildPrefix();
            }
            appendGroup(canonical, body);
        }
        if (candidate) {
            if (matched == candidate->groupsView.size()) {
                StartupTiming::mark("source_index_cache_hit");
                base = std::move(candidate);
                loadedFromMap = true;
                checkCancelled(cancelled);
                if (!receipt.empty() && projections::isPathMmapSafe(receiptPath))
                    (void)projections::writeMappedProjection(receiptPath, receiptMagic, 1, receipt, {});
            } else {
                rebuildPrefix();
            }
        }
        checkCancelled(cancelled);
    }

    if (!loadedFromMap) {
        base->bindHeap();
        std::sort(base->members.begin(), base->members.end(),
            [&](const Base::MemberEntry &a, const Base::MemberEntry &b) {
                if (a.hash != b.hash) return a.hash < b.hash;
                return base->stringAt(a.textOffset, a.textSize) < base->stringAt(b.textOffset, b.textSize);
            });
        for (std::size_t i = 1; i < base->members.size(); ++i) {
            const auto &prev = base->members[i - 1];
            const auto &curr = base->members[i];
            if (prev.hash == curr.hash
                && base->stringAt(prev.textOffset, prev.textSize) == base->stringAt(curr.textOffset, curr.textSize)) {
                invalidProjection();
            }
        }

        bool publishedMap = false;
        if (mappingEnabled && !stamp.empty() && projections::isPathMmapSafe(cachePath)) {
            const auto asBytes = [](const auto &vec) -> std::span<const std::byte> {
                if (vec.empty()) return {};
                return std::as_bytes(std::span(vec));
            };
            const std::array<projections::SectionSpec, 4> sections = {{
                {Base::SecStrings, 8, asBytes(base->strings)},
                {Base::SecBlobs, 8, asBytes(base->blobs)},
                {Base::SecGroups, 8, asBytes(base->groups)},
                {Base::SecMembers, 8, asBytes(base->members)},
            }};
            checkCancelled(cancelled);
            if (projections::writeMappedProjection(cachePath, Base::kMagic, Base::kFormatVersion, stamp, sections)) {
                auto reopened = projections::openMappedProjection(cachePath, Base::kMagic, Base::kFormatVersion,
                    {.expectedStamp = stamp, .verifyPayloadChecksum = true});
                if (reopened && base->bindMapped(std::move(reopened.snapshot))) {
                    publishedMap = true;
                    AllocatorTuning::reclaimUnusedMemory();
                }
            }
        }
        if (!publishedMap) {
            base->strings.shrink_to_fit();
            base->blobs.shrink_to_fit();
            base->groups.shrink_to_fit();
            base->members.shrink_to_fit();
            base->bindHeap();
        }
    }
    StartupTiming::mark("source_groups_ready");
    base->listingOwnersRead = storeResult([&] {
        const auto version = pragma(db, "PRAGMA user_version");
        std::set<std::string> ambiguous;
        const auto recordOwner = [&](std::string_view idView, std::string_view extView, std::string_view acctView) {
            if (extView.empty() || acctView.empty()) return;
            std::string id(idView);
            if (ambiguous.contains(id)) return;
            ListingObservationOwner owner{std::string(extView), std::string(acctView)};
            const auto [it, inserted] = base->listingOwners.emplace(id, owner);
            if (!inserted && (it->second.extension != owner.extension || it->second.account != owner.account)) {
                base->listingOwners.erase(it);
                ambiguous.insert(std::move(id));
            }
        };
        if (version >= detail::observationCoordinateSchemaVersion) {
            Query rows(db, R"(SELECT public_id,extension,account FROM ops_observation_identity
                WHERE scope=1 AND public_id>='listing_' AND public_id<'listing`' AND record_kind='listing')");
            while (rows.next()) {
                checkCancelled(cancelled);
                recordOwner(rows.text(0), rows.text(1), rows.text(2));
            }
            Query legacy(db, R"(SELECT public_id,extension,account FROM ops_observation_identity_v29
                WHERE public_id>='listing_' AND public_id<'listing`' AND record_kind='listing'
                    AND extension<>'' AND account<>'')");
            while (legacy.next()) {
                checkCancelled(cancelled);
                if (!base->listingOwners.contains(std::string(legacy.text(0)))
                    && !ambiguous.contains(std::string(legacy.text(0)))) {
                    recordOwner(legacy.text(0), legacy.text(1), legacy.text(2));
                }
            }
        } else if (version >= detail::observationSchemaVersion) {
            Query rows(db, R"(SELECT public_id,extension,account FROM ops_observation_identity
                WHERE public_id>='listing_' AND public_id<'listing`' AND record_kind='listing')");
            while (rows.next()) {
                checkCancelled(cancelled);
                recordOwner(rows.text(0), rows.text(1), rows.text(2));
            }
        }
    }).has_value();
    contents->base = std::move(base);

    auto unavailable = std::make_shared<std::set<std::int64_t>>();
    Query roots(db, "SELECT root FROM ops_file_root_unavailable");
    while (roots.next()) {
        checkCancelled(cancelled);
        unavailable->insert(roots.integer(0));
    }
    contents->unavailableRoots = std::move(unavailable);
    read.commit();
    checkCancelled(cancelled);
    output = std::move(published);
    output->store(std::shared_ptr<const SourceIndex>(new SourceIndex(std::move(contents))));
}

SourceIndexWriter::~SourceIndexWriter()
{
    if (output) output->store({});
}

namespace {

// Lists the files a commit touches. The entry of a new revision precedes the
// commit and is withdrawn when the transaction does not complete.
class CatalogueChangeEntry {
public:
    CatalogueChangeEntry(const Database &db, const CatalogueCommit &change, bool advanced,
        const std::function<bool()> &cancelled)
    {
        // A commit that keeps the revision still reaches the rows that repeat
        // personal state or a file version. A projection of this revision may
        // predate it.
        if (!advanced && change.invalidation.annotations.empty() && change.changedLocalFiles.empty()) return;
        Query row(db, "SELECT revision FROM ops_catalogue_revision WHERE singleton=1");
        if (!row.next()) return;
        store = catalogueChangeStore(db);
        if (store.empty()) return;
        revision = row.integer(0);
        pending = advanced;
        if (advanced) {
            files = changedCatalogueFiles(db, change, cancelled);
        } else {
            CatalogueCommit personal{change.frontier, change.changed, {}, {}};
            personal.invalidation.annotations = change.invalidation.annotations;
            personal.changedLocalFiles = change.changedLocalFiles;
            personal.changedReleases.emplace();
            files = changedCatalogueFiles(db, personal, cancelled);
        }
        if (pending) CatalogueChangeLog::record(store, revision, std::move(files));
    }
    ~CatalogueChangeEntry()
    {
        if (pending) CatalogueChangeLog::discard(store, revision);
    }
    CatalogueChangeEntry(const CatalogueChangeEntry &) = delete;
    CatalogueChangeEntry &operator=(const CatalogueChangeEntry &) = delete;

    void committed()
    {
        if (!pending && !store.empty()) CatalogueChangeLog::note(store, revision, std::move(files));
        pending = false;
    }

private:
    std::string store;
    std::int64_t revision = 0;
    CatalogueChangeLog::Files files;
    bool pending = false;
};

}

void SourceIndexWriter::commit(Transaction &tx, const CatalogueCommit &change, bool catalogueChanged,
    const std::function<bool()> &cancelled, const std::function<void()> &beforeCommit,
    const QueueRevision::Fence *queueRevision)
{
    using Data = SourceIndex::Data;
    AffectedRecordings affected(db, cancelled);
    for (const auto &link : change.invalidation.links)
        if (const auto *endpoint = std::get_if<EntityTarget>(&link.to); endpoint && bindingLink(link.relation))
            affected.target(endpoint->id);
    for (const auto &alias : change.invalidation.aliases) {
        if (alias.relation != AliasRelation::SameAs) continue;
        if (musicdata::prefix(alias.id) == "listing") affected.listing(alias.id);
        else affected.target(alias.id);
    }
    for (const auto &listing : change.changedListingInstances) affected.listing(listing);
    for (const auto &file : change.changedLocalFiles) {
        Query targets(db, R"(SELECT k.to_term FROM identity i CROSS JOIN link_key k
            WHERE i.public_id=?1 AND k.from_rid=i.rid AND k.relation='file-of' AND k.state=3)", file);
        while (targets.next()) affected.target(targets.text(0));
    }

    // A rating, an identifier or another decision about the own recording of a
    // moved file brings that recording back.
    Query moved(db, R"(SELECT 1 FROM identity t JOIN link_key k ON k.to_rid=t.rid AND k.relation='file-of'
        JOIN ops_binding_source s ON s.file_rid=k.from_rid WHERE t.public_id=?1 AND s.rule=?2 LIMIT 1)");
    const auto decided = [&](std::string_view id) {
        const auto kind = musicdata::prefix(id);
        if ((kind != "recording" && kind != "track") || affected.ids.contains(id)) return;
        moved.bindText(1, id);
        moved.bindText(2, binding::localMoveRule);
        const bool own = moved.next();
        moved.reset();
        if (own) affected.target(id);
    };
    for (const auto &annotation : change.invalidation.annotations) decided(annotation.subject);
    for (const auto &link : change.invalidation.links) {
        decided(link.from);
        if (const auto *endpoint = std::get_if<EntityTarget>(&link.to)) decided(endpoint->id);
    }

    const auto old = output ? output->load() : nullptr;
    std::array<std::shared_ptr<Data::Shard>, Data::shardCount> edits;
    bool changed = old && change.changedFileRoot.has_value();
    if (!affected.ids.empty()) {
        project(db, affected, cancelled, [&](const AliasGroup &group, std::vector<IndexedSource> sources) {
            IndexedRecordingSources fresh{group.canonical, std::move(sources), group.members};
            if (old) {
                for (auto &source : fresh.sources) {
                    auto *listing = std::get_if<ListingSourceAddress>(&source.address);
                    if (!listing || !listing->accountScoped) continue;
                    auto owner = storeResult([&] { return readListingObservationOwner(db, source.accepted.id); });
                    listing->ownerRead = owner.has_value();
                    if (owner) listing->owner = std::move(*owner);
                }
            }
            const auto previous = old ? old->find(group.canonical) : nullptr;
            if (previous && *previous == fresh) return;

            const bool hasSources = !fresh.sources.empty();
            if (hasSources && persistGroup(db, fresh) && !catalogueChanged) {
                // A listing can change the published source index independently
                // of the local catalogue. Require both sides to exclude files.
                const auto listingsOnly = [&](const IndexedRecordingSources &entry) {
                    return entry.canonical == group.canonical && entry.members.size() == 1
                        && std::ranges::all_of(entry.sources, [](const IndexedSource &source) {
                            return source.accepted.kind == RecordingSourceKind::Listing;
                        });
                };
                catalogueChanged = !old || !listingsOnly(fresh) || (previous && !listingsOnly(*previous))
                    || change.invalidation.links.size() != 1
                    || change.invalidation.links.front().relation != "listing-of"
                    || !change.invalidation.aliases.empty() || !change.changedLocalFiles.empty()
                    || !change.changedListingInstances.empty() || change.changedFileRoot.has_value();
            }
            const Data::Entry entry = old && hasSources
                ? std::make_shared<const IndexedRecordingSources>(std::move(fresh)) : nullptr;
            for (const auto &member : group.members) {
                checkCancelled(cancelled);
                const auto prior = old ? old->find(member) : nullptr;
                if ((member != group.canonical || !hasSources)
                    && (!old || (prior && prior->canonical == member)))
                    catalogueChanged |= eraseGroup(db, member);
                if (!old || (!prior && !entry)) continue;
                changed = true;
                const auto slot = Data::shardFor(member);
                auto &edit = edits[slot];
                if (!edit) {
                    const auto &original = old->data->overlays[slot];
                    edit = original ? std::make_shared<Data::Shard>(*original) : std::make_shared<Data::Shard>();
                }
                if (entry) {
                    edit->insert_or_assign(member, entry);
                } else if (old->data->base && old->data->base->lookupGroup(member)) {
                    edit->insert_or_assign(member, nullptr);
                } else {
                    edit->erase(member);
                }
            }
        });
    }
    std::shared_ptr<const SourceIndex> candidate;
    if (changed) {
        auto contents = std::make_shared<Data>(*old->data);
        ++contents->revision;
        for (std::size_t slot = 0; slot < edits.size(); ++slot)
            if (edits[slot]) contents->overlays[slot] = std::move(edits[slot]);
        if (const auto root = change.changedFileRoot) {
            auto unavailable = std::make_shared<std::set<std::int64_t>>(*contents->unavailableRoots);
            if (Query(db, "SELECT 1 FROM ops_file_root_unavailable WHERE root=?1", *root).next())
                unavailable->insert(*root);
            else
                unavailable->erase(*root);
            contents->unavailableRoots = std::move(unavailable);
        }
        candidate.reset(new SourceIndex(std::move(contents)));
    }

    checkCancelled(cancelled);
    // Allocate retirement capacity before the commit. Rollback leaves both
    // the published index and its reclamation list intact.
    std::list<std::shared_ptr<const SourceIndex>> replacement;
    if (candidate) replacement.emplace_back();
    if (catalogueChanged) db.exec("UPDATE ops_catalogue_revision SET revision=revision+1 WHERE singleton=1");
    CatalogueChangeEntry listed(db, change, catalogueChanged, cancelled);
    if (beforeCommit) beforeCommit();
    checkCancelled(cancelled);
    {
        const auto lock = queueRevision ? queueRevision->lockIfCurrent() : std::nullopt;
        if (queueRevision && !lock)
            fail(CoreErrorCode::StaleRevision, "Queue revision is stale or invalid");
        tx.commit();
    }
    listed.committed();
    if (candidate) {
        replacement.front() = output->exchange(std::move(candidate));
        retired.splice(retired.end(), replacement);
    }
    retired.remove_if([](const auto &snapshot) { return snapshot.use_count() == 1; });
}

}
}
