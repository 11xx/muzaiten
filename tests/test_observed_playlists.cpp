#include "NativeTest.h"
#include "domain/CoreStore.h"
#include "NativeTestSupport.h"
#include "domain/DomainStoreFixture.h"
#include "domain/ProcessCoordinator.h"
#include "extensions/ExtensionTypes.h"
#include "musicdata/DocumentReader.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "native/Crypto.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "runtime/ObservedExport.h"
#include "runtime/ObservedPlaylists.h"

#include <cstdio>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <optional>
#include <sqlite3.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace {
using Object = muzaiten::native::Json;
using Array = muzaiten::native::Json;
namespace md = muzaiten::musicdata;
namespace nj = muzaiten::native;

bool arrayContains(const Array &arr, std::string_view value)
{
    if (!arr.is_array()) return false;
    for (const auto &item : arr) {
        if (item.is_string() && item.get_ref<const std::string &>() == value) return true;
    }
    return false;
}

std::string decodeBase64ToString(std::string_view b64)
{
    const auto decoded = nj::fromBase64(b64);
    if (!decoded) return {};
    return std::string(reinterpret_cast<const char *>(decoded->data()), decoded->size());
}

Object track(const std::string &occurrence)
{
    return Object{{"kind", "track"}, {"title", "A"}, {"artist", "Artist"}, {"release", Object{{"title", "Album"}}},
                  {"duration_ms", 105000}, {"occurrence_key", occurrence}, {"playable", "playable"},
                  {"source", Object{{"service", "music"}, {"item", "track"}, {"key", "T"}}},
                  {"artwork", Object{{"handle", "temporary"}}}, {"delivering_key", "temporary"}};
}

Object detail(Array items, int total, bool more = false, const std::string &account = "one", int generation = 3)
{
    return Object{{"kind", "item"}, {"collection_kind", "finite"}, {"ordering", "newest-first"},
                  {"account_pin", account},
                  {"session", Object{{"extension_id", "extension"}, {"connection_id", "conn-" + account},
                                     {"connection_generation", generation}, {"process_generation", 42}}},
                  {"item", Object{{"kind", "playlist"}, {"title", "My playlist"},
                                  {"source", Object{{"service", "music"}, {"item", "playlist"}, {"key", "P"}}}}},
                  {"items", std::move(items)}, {"total_count", total}, {"has_more", more},
                  {"next_cursor", more ? "temporary" : ""}};
}

std::vector<md::Value> records(const Object &output)
{
    const std::string bytes = decodeBase64ToString(nj::getString(output, "mzt_base64"));
    std::istringstream stream(bytes);
    if (md::readDocument(stream).carrier != md::Carrier::Mzt) return {};
    stream.clear();
    stream.seekg(0);
    md::FrameReader reader(stream);
    std::vector<md::Value> result;
    while (auto frame = reader.nextFrame()) {
        md::ByteView rest(*frame);
        while (!rest.empty()) {
            auto [record, used] = md::decodeNextRecord(rest, 1024 * 1024);
            result.push_back(std::move(record));
            rest = rest.subspan(used);
        }
    }
    return result;
}

const md::Value *nth(const std::vector<md::Value> &doc, std::string_view kind, int index = 0)
{
    for (const auto &record : doc) {
        if (const auto *value = md::member(record, kind); value && index-- == 0) return value;
    }
    return nullptr;
}

std::int64_t integer(const md::Value *record, std::string_view key)
{
    const auto *value = md::get<std::uint64_t>(md::member(record, key));
    return value ? static_cast<std::int64_t>(*value) : -1;
}

namespace d = muzaiten::domain;

template<class T, class Start>
T await(Start start)
{
    std::optional<d::CoreResult<T>> result;
    start([&](d::CoreResult<T> value) { result.emplace(std::move(value)); });
    if (!nt::waitFor([&] { return result.has_value(); }, 10000)) {
        throw std::runtime_error("Timed out waiting for import");
    }
    return d::detail::checkedResult(std::move(*result));
}

bool writeNewOwnerOnlyFile(const std::string &path, const std::vector<std::uint8_t> &raw)
{
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    std::size_t off = 0;
    while (off < raw.size()) {
        const ssize_t n = ::write(fd, raw.data() + off, raw.size() - off);
        if (n <= 0) {
            ::close(fd);
            return false;
        }
        off += static_cast<std::size_t>(n);
    }
    return ::close(fd) == 0;
}

void verifyArtwork()
{
    using namespace md;
    using d::detail::checkedResult;
    const auto check = [](bool ok, const std::string &why) {
        if (!ok) throw std::runtime_error(why);
    };
    nt::TempDir root;
    check(root.isValid(), "Fixture directory");
    const auto profileFor = [&](const std::string &sub) {
        AppPaths::Profile profile;
        profile.root = root.filePathString(sub);
        profile.data = profile.root + "/data";
        profile.state = profile.root + "/state";
        profile.config = profile.root + "/config";
        profile.cache = profile.root + "/cache";
        return profile;
    };
    const auto profile = profileFor("source");
    const auto generation = d::GenerationId::mint();
    const auto path = checkedResult(d::CorePath::checked(profile, generation));
    auto core = checkedResult(d::DomainStoreFixture::open(path, d::CoreOpen::Initialize));
    const auto origin = checkedResult(core.installation()).writerOrigin;
    auto pointer = object();
    setMember(pointer, "generation", stringValue(generation.text()));
    setMember(pointer, "version", Value{std::uint64_t{1}});
    const auto raw = encodeRecord(pointer);
    const std::string selectedPath = profile.data + "/generations/selected.cbor";
    check(writeNewOwnerOnlyFile(selectedPath, raw), "Could not pin fixture generation");

    const auto mint = [](std::string_view name) { return TypeId::mint(name).format(); };
    const auto rec = mint("recording"), pub = mint("listing"), priv = mint("listing");
    const auto seed = [&](RecordKind kind, const Value &body) {
        const auto bytes = encodeRecord(body);
        const d::CatalogueRecord record{kind, bytes};
        checkedResult(d::DomainStoreFixture::accept(core, {{Carrier::Mlb, origin, {}, {}}, {&record, 1}}));
    };
    const auto idBody = [](std::string_view id) {
        auto body = object();
        setMember(body, "id", stringValue(id));
        return body;
    };
    const auto link = [&](std::string_view from, std::string_view relation, std::string_view to) {
        auto body = idBody(mint("link"));
        setMember(body, "origin", stringValue(origin));
        setMember(body, "relation", stringValue(relation));
        setMember(body, "from", stringValue(from));
        setMember(body, "to", stringValue(to));
        setMember(body, "state", stringValue("accepted"));
        setMember(body, "at", Value{std::uint64_t{1}});
        setMember(body, "supersedes", Value{Value::Array{}});
        seed(RecordKind::Link, body);
    };
    seed(RecordKind::Recording, idBody(rec));
    for (const auto &id : {pub, priv}) {
        auto body = idBody(id);
        setMember(body, "scope", stringValue(id == pub ? "public" : "account"));
        setMember(body, "service", stringValue("music"));
        setMember(body, "key", stringValue("T"));
        seed(RecordKind::Listing, body);
        link(id, "listing-of", rec);
        d::detail::Database writer(path.filePath(), true);
        d::detail::write(writer, "INSERT INTO ops_observation_identity VALUES(?,?,?,'music','track','T','listing',?)",
            id == pub ? 0 : 1, id == pub ? "" : "extension", id == pub ? "" : "one", id);
    }
    Bytes thumb(25, 0);
    thumb[3] = 7;
    thumb.back() = 255;
    const Bytes palette{1, 0, 0, 0, 0, 0, 0, 4, 0}, pdq(33, 0x55);
    const auto image = [&](const std::string &art, const std::string &listing, std::uint8_t byte, bool measured) {
        const bool catalogue = listing == pub;
        auto evidence = idBody(mint("evidence"));
        const auto id = std::string(textMember(evidence, "id"));
        setMember(evidence, "subject", stringValue(art));
        setMember(evidence, "origin", stringValue(origin));
        setMember(evidence, "at", Value{std::uint64_t{2}});
        setMember(evidence, "method", stringValue("derived"));
        setMember(evidence, "kind", stringValue(catalogue ? "catalogue-image/1" : "private-image/1"));
        auto attribution = object();
        setMember(attribution, "scope", stringValue(catalogue ? "public" : "private"));
        setMember(attribution, "ref", stringValue(listing));
        setMember(evidence, "attribution", std::move(attribution));
        auto locator = object();
        setMember(locator, "service", stringValue("music"));
        setMember(locator, "key", stringValue(catalogue ? "public-image" : "private-image-key"));
        auto value = object();
        if (catalogue) {
            value = std::move(locator);
        } else {
            auto source = object();
            setMember(source, "account", std::move(locator));
            setMember(value, "source", std::move(source));
            setMember(evidence, "class", stringValue("private"));
        }
        setMember(value, "sha256", Value{Bytes(32, byte)});
        if (measured) {
            auto sigs = object();
            setMember(sigs, "placeholder/1", Value{thumb});
            setMember(sigs, "palette/1", Value{palette});
            setMember(sigs, "pdq/2", Value{pdq});
            setMember(value, "signatures", std::move(sigs));
        }
        setMember(evidence, "value", std::move(value));
        seed(RecordKind::Evidence, evidence);
        return id;
    };
    const auto art = mint("artwork");
    seed(RecordKind::Artwork, idBody(art));
    const auto publicEvidence = image(art, pub, 1, true);
    const auto privateEvidence = image(art, priv, 1, true);
    link(rec, "depicted-by", art);

    auto row = [](const std::string &key, const std::string &scope) {
        auto item = track(key);
        item["source"] = Object{{"service", "music"}, {"item", "track"}, {"key", "T"}, {"scope", scope}};
        return item;
    };
    auto a = row("first", "public"), b = row("second", "public"), c = row("third", "account");
    auto unheld = row("hint", "public"), provisional = row("staged", "public");
    unheld["source"] = Object{{"service", "music"}, {"item", "track"}, {"key", "other"}, {"scope", "public"}};
    unheld["recording_id"] = rec;
    provisional["artwork"] = Object{{"provisional", true}, {"ref", "https://example.invalid/secret"}};
    ObservedPlaylists store(profile);
    std::string error;
    const auto observed = store.observe(detail(Array::array({a, b, c, unheld, provisional}), 5), &error);
    const auto id = nj::getString(observed, "id"), revision = nj::getString(observed, "revision");
    const auto out = store.exportMzt(id, revision, &error);
    check(!out.empty(), error);
    const auto doc = records(out);
    const auto coverage = nj::getObjectOrEmpty(out, "coverage");
    check(nj::getInt(coverage, "matched") == 3 && nj::getInt(coverage, "unbound") == 1 && nj::getInt(coverage, "excluded") == 1
            && nj::getInt(coverage, "pdq") == 3 && nj::getInt(coverage, "palette") == 3 && nj::getInt(coverage, "placeholder") == 3,
        coverage.dump());
    check(nth(doc, "artwork") && !nth(doc, "artwork", 1) && nth(doc, "evidence", 1)
            && !nth(doc, "evidence", 2) && nth(doc, "link") && !nth(doc, "link", 1),
        "Wrong artwork closure");
    for (int i = 0; i < 5; ++i) {
        const auto *place = nth(doc, "occurrence", i);
        check(place
                && textMember(*place, "id") == nj::getString(nj::getArrayOrEmpty(observed, "items").at(static_cast<size_t>(i)), "occurrence_id")
                && textMember(*place, "status") == (i < 3 ? "resolved" : "unresolved")
                && textMember(*place, "bound_to") == (i < 2 ? pub : i == 2 ? priv : ""),
            "Wrong occurrence linkage");
    }
    const std::string file = root.filePathString("private.mzt");
    check(ObservedExport::publish(out, file), "Cannot publish private file");
    check(readMztForImport(file).carrier == Carrier::Mzt, "Native ingress");
    const auto destination = checkedResult(d::HistoryPath::checked(profileFor("receiver"), d::GenerationId::mint()));
    muzaiten::test::ProcessCoordinator importer;
    await<void>([&](auto ready) {
        importer = muzaiten::test::makeProcessCoordinator(destination, d::DomainOpen::InitializePair, ready);
    });
    const auto imported = await<d::PortableImportOutcome>([&](auto reply) {
        checkedResult(importer->submit(importer->aliveToken(), d::ImportPortable{file, {}}, reply));
    });
    check(imported.playlists == 1, "Offline playlist import");
    auto receiver = checkedResult(d::CoreStore::open(destination.corePath()));
    for (const auto &e : {publicEvidence, privateEvidence}) {
        const auto held = checkedResult(receiver.find(e));
        check(held.has_value(), "Missing imported evidence");
        const auto body = decodeRecord(held->body);
        const auto *sigs = member(member(body, "value"), "signatures");
        check(get<Bytes>(member(sigs, "pdq/2")) && *get<Bytes>(member(sigs, "pdq/2")) == pdq
                && get<Bytes>(member(sigs, "placeholder/1")) && *get<Bytes>(member(sigs, "placeholder/1")) == thumb
                && get<Bytes>(member(sigs, "palette/1")) && *get<Bytes>(member(sigs, "palette/1")) == palette,
            "Changed imported signature bytes");
    }

    const auto shared = store.exportMzt(id, revision, &error, true, true);
    check(!shared.empty(), error);
    const auto portable = records(shared);
    check(nth(portable, "evidence") && !nth(portable, "evidence", 1)
            && textMember(*nth(portable, "evidence"), "id") == publicEvidence && nth(portable, "link")
            && !nth(portable, "binding"),
        "Share leaked private evidence or dropped catalogue image");
    const std::string bytes = decodeBase64ToString(nj::getString(shared, "mzt_base64"));
    check(bytes.find("private-image-key") == std::string::npos
            && bytes.find("secret") == std::string::npos
            && bytes.find("artwork_receipt") == std::string::npos
            && bytes.find("conn-one") == std::string::npos,
        "Disallowed source");
    const auto plain = store.exportMzt(id, revision, &error, true);
    check(!plain.empty() && !nth(records(plain), "artwork"), error);
    const auto other = store.observe(detail(Array::array({c}), 1, false, "another"), &error);
    check(nj::getInt(nj::getObjectOrEmpty(store.exportMzt(nj::getString(other, "id")), "coverage"), "unbound") == 1, "Cross-account artwork");
    const auto pending = row("pending", "public");
    auto pinned = pending;
    std::string sha02;
    sha02.reserve(64);
    for (int i = 0; i < 32; ++i) sha02 += "02";
    pinned["artwork"] = Object{{"sha256", sha02}};
    const auto later = store.observe(detail(Array::array({pinned}), 1), &error);
    const auto pendingRevision = nj::getString(later, "revision");
    check(nj::getInt(nj::getObjectOrEmpty(store.exportMzt(id, pendingRevision), "coverage"), "pending") == 1, "Unpinned replacement");
    const auto art2 = mint("artwork");
    seed(RecordKind::Artwork, idBody(art2));
    image(art2, pub, 2, false);
    link(rec, "depicted-by", art2);
    const auto unsignedFile = store.exportMzt(id, pendingRevision, &error);
    check(nj::getInt(nj::getObjectOrEmpty(unsignedFile, "coverage"), "pending") == 1 && nth(records(unsignedFile), "artwork"),
        "Unsigned observation");
    const auto unsignedSnapshot = store.observe(detail(Array::array({pinned}), 1), &error);
    image(art2, pub, 2, true);
    check(nj::getInt(nj::getObjectOrEmpty(store.exportMzt(id, nj::getString(unsignedSnapshot, "revision")), "coverage"), "pdq") == 1,
        "Unsigned snapshot lost the matching measurement");
    const auto signedFile = store.exportMzt(id, pendingRevision, &error);
    check(nj::getInt(nj::getObjectOrEmpty(signedFile, "coverage"), "placeholder") == 1, "Pinned late measurement");
    const auto ambiguous = store.observe(detail(Array::array({pending}), 1), &error);
    check(nj::getInt(nj::getObjectOrEmpty(store.exportMzt(id, nj::getString(ambiguous, "revision")), "coverage"), "ambiguous") == 1,
        "Ambiguous edition was guessed");
    check(ObservedPlaylists(profile).exportMzt(id, revision, &error) == out, "Historical cover drift");
    const auto copy = store.fork("Recovered copy", nj::getArrayOrEmpty(store.read(id, revision), "items"), &error);
    check(nj::getObjectOrEmpty(store.exportMzt(nj::getString(copy, "id")), "coverage") == coverage, "Recovery lost evidence");
    auto changed = nj::getArrayOrEmpty(copy, "items").at(2);
    changed["source_account"] = "another";
    const auto wrongOwner = store.fork("Different owner", Array::array({changed}), &error);
    check(!nth(records(store.exportMzt(nj::getString(wrongOwner, "id"))), "artwork"), "Reused foreign receipt");
    ExtensionPlaylistDetail remote;
    remote.playlistId = "remote";
    remote.title = "Recovery";
    remote.revision = "remote-version";
    remote.complete = true;
    remote.collectionKind = "finite";
    remote.totalCount = 1;
    remote.items.push_back(ExtensionPlaylistItem{"T", "recovery", {}, {}});
    const auto recovery = store.preserveRemote("extension", "one", 3, "music", remote, &error);
    const auto backup = store.exportMzt(nj::getString(recovery, "id"), nj::getString(recovery, "revision"), &error);
    check(!backup.empty() && nj::getInt(nj::getObjectOrEmpty(backup, "coverage"), "matched") == 1
            && textMember(*nth(records(backup), "occurrence"), "bound_to") == priv,
        "Recovery binding");
    std::error_code rmEc;
    check(std::filesystem::remove(selectedPath, rmEc) && !rmEc, "Could not detach fixture generation");
    check(store.exportMzt(id, revision, &error) == out, "Sealed evidence depends on live Core");

    Array many = Array::array();
    for (int i = 0; i < 5000; ++i) {
        auto item = track(std::to_string(i));
        std::string title;
        for (int block = 0; block < 8; ++block) {
            title += nj::sha256Hex(std::to_string(i * 8 + block));
        }
        item["title"] = title;
        many.push_back(std::move(item));
    }
    const auto large = store.fork("Large", many, &error);
    const auto largeId = nj::getString(large, "id"), largeRevision = nj::getString(large, "revision");
    check(!largeId.empty() && store.exportMzt(largeId, largeRevision, &error).empty()
            && error.contains(".mzt"),
        "Oversized inline reply accepted");
    const std::filesystem::path destinationFile = root.filePath("large.mzt");
    const auto written = store.exportMzt(largeId, largeRevision, &error, false, false, destinationFile.string());
    const auto destSize = nt::fileSize(destinationFile);
    check(nj::getBool(written, "written") && !written.contains("mzt_base64")
            && written.dump().size() < 1024 && destSize.has_value() && *destSize > 768U * 1024U
            && readMztForImport(destinationFile.string()).carrier == Carrier::Mzt,
        error);
}
} // namespace

int main()
{
    muzaiten::native::EventLoop loop;
    muzaiten::native::EventLoopScope loopScope(&loop);

    std::string error;
#define CHECK(condition)                                                                        \
    do {                                                                                        \
        if (!(condition)) {                                                                     \
            std::fprintf(stderr, "Line %d: %s (%s)\n", __LINE__, #condition, error.c_str());    \
            return 1;                                                                           \
        }                                                                                       \
    } while (false)

    nt::TempDir temp;
    CHECK(temp.isValid());
    AppPaths::Profile profile;
    profile.data = temp.filePathString("data");
    auto first = track("first");
    first["added_at_ms"] = 1711111111234LL;
    auto second = track("second");
    auto missing = track("third");
    missing["playable"] = "unplayable";
    missing["title"] = "Unavailable";
    const Array all = Array::array({first, second, missing});
    std::string id, partial;
    {
        ObservedPlaylists store(profile);
        CHECK(store.list(&error).empty() && error.empty());
        CHECK(!nt::fileExists(profile.data));
        auto card = detail(all, 3);
        card["kind"] = "page";
        CHECK(store.observe(card).empty() && !nt::fileExists(profile.data));
        const auto seen = store.observe(detail(Array::array({first}), 3, true), &error);
        CHECK(!seen.empty() && !nj::getBool(seen, "complete"));
        id = nj::getString(seen, "id");
        partial = nj::getString(seen, "revision");
        CHECK(!id.empty() && !partial.empty());
    }

    ObservedPlaylists store(profile);
    CHECK(nj::getString(store.lookup("music", "one", "P", &error), "revision") == partial);
    CHECK(store.lookup("music", "two", "P").empty());
    CHECK(store.lookup("other", "one", "P").empty());
    CHECK(store.lookup("music", "one", "Q").empty());
    CHECK(nj::getString(store.observe(detail(Array::array({second}), 1, false, "two")), "id") != id);
    CHECK(store.list().size() == 2 && !store.list().front().contains("items"));
    const auto saved = store.observe(detail(all, 3), &error);
    const auto complete = nj::getString(saved, "revision");
    CHECK(nj::getBool(saved, "complete") && nj::getString(saved, "id") == id && partial != complete);
    const auto rows = nj::getArrayOrEmpty(saved, "items");
    CHECK(rows.size() == 3);
    CHECK(rows.at(0)["occurrence_id"] != rows.at(1)["occurrence_id"]);
    CHECK(rows.at(0)["occurrence_id"] == nj::getArrayOrEmpty(store.read(id, partial), "items").at(0)["occurrence_id"]);
    CHECK(!rows.at(1).contains("added_at_ms"));
    CHECK(saved.dump().find("temporary") == std::string::npos && !saved.contains("session"));
    CHECK(nj::getString(store.observe(detail(all, 3)), "revision") == complete);
    CHECK(store.history(id).size() == 2);
    auto conflict = detail(all, 3);
    conflict["account_pin"] = "two";
    CHECK(store.observe(conflict).empty());
    conflict["session"] = Object{{"extension_id", "different"}, {"connection_id", "c"}, {"connection_generation", 1}};
    CHECK(store.observe(conflict).empty());
    const auto exact = store.exportMzt(id, {}, &error);
    CHECK(!exact.empty() && arrayContains(nj::getArrayOrEmpty(exact, "losses"), "artwork-unbound"));
    CHECK(nj::getString(store.commit(id, complete, rows, &error), "revision") == complete);
    CHECK(store.history(id).size() == 2 && !nj::getBool(store.read(id), "local"));
    CHECK(store.observe(detail(Array::array({first, first}), 2)).empty());
    CHECK(store.observe(detail(all, 3, false, "one", 2)).empty());
    CHECK(store.observe(detail(all, 3, false, "", 4)).empty());
    CHECK(nj::getString(store.read(id), "revision") == complete);
    auto reopenedDetail = detail(Array::array({second}), 3, false, "one", 4);
    const auto partialAgain = store.observe(reopenedDetail);
    CHECK(nj::getString(partialAgain, "id") == id && nj::getInt(partialAgain, "generation") == 4 && !nj::getBool(partialAgain, "complete"));
    reopenedDetail.erase("total_count");
    CHECK(!nj::getBool(store.observe(reopenedDetail), "complete"));
    CHECK(nj::getString(store.read(id), "revision") == complete);
    CHECK(store.observe(detail(Array::array(), 0)).empty());
    const auto cleared = store.observe(detail(Array::array(), 0, false, "one", 4), &error);
    CHECK(nj::getBool(cleared, "complete") && nj::getInt(store.read(id), "count", -1) == 0);
    CHECK(nj::getArrayOrEmpty(store.read(id, complete), "items") == rows);
    CHECK(store.read(id, "wrong").empty());
    const auto recovered = store.fork("Recovered", rows, &error);
    CHECK(nj::getString(recovered, "id") != id && nj::getBool(recovered, "independent") && nj::getString(recovered, "account").empty());
    CHECK(nj::getInt64(nj::getArrayOrEmpty(recovered, "items").at(0), "added_at_ms") == 1711111111234LL);
    CHECK(store.fork("  ", rows).empty());
    CHECK(store.commit(id, complete, rows).empty());

    const auto refreshed = store.observe(detail(all, 3, false, "one", 4), &error);
    const auto base = nj::getArrayOrEmpty(refreshed, "items");
    CHECK(base.size() == 3);
    const auto edit = store.commit(id, nj::getString(refreshed, "revision"),
        Array::array({base.at(2), base.at(0), base.at(1)}), &error, "Edited");
    CHECK(nj::getBool(edit, "local") && nj::getString(edit, "title") == "Edited");
    CHECK(nj::getArrayOrEmpty(edit, "items").front() == base.at(2));
    CHECK(store.commit(id, nj::getString(refreshed, "revision"), Array::array()).empty());
    const auto incoming = store.observe(detail(Array::array({second}), 1, false, "one", 4), &error);
    const auto pinned = ObservedPlaylists(profile).read(id);
    CHECK(pinned["revision"] == edit["revision"] && pinned["latest_observation"] == incoming["revision"]);
    CHECK(nj::getArrayOrEmpty(store.read(id, nj::getString(incoming, "revision")), "items").size() == 1);
    auto mix = detail(Array::array({track(""), track("")}), 2, false, "two");
    mix["detail_dynamic"] = true;
    const auto observedMix = store.observe(mix, &error);
    CHECK(!nj::getBool(observedMix, "complete") && nj::getString(observedMix, "collection_kind") == "generated");
    CHECK(nj::getArrayOrEmpty(observedMix, "items").size() == 2);
    CHECK(store.observe(mix)["revision"] == observedMix["revision"]);
    CHECK(store.history(nj::getString(observedMix, "id")).size() == 2);

    const auto prefix = store.observe(detail(Array::array({track(""), track("")}), 3, true, "three"), &error);
    const auto prefixRevision = nj::getString(prefix, "revision");
    const auto page = detail(Array::array({track(""), track(""), first}), 3, false, "three");
    auto different = page;
    different["session"] = Object{{"extension_id", "extension"}, {"connection_id", "fresh"}, {"connection_generation", 3}};
    CHECK(store.observe(different, nullptr, prefixRevision).empty());
    CHECK(store.observe(detail(Array::array({track(""), track(""), first}), 3, false, "three", 4), nullptr, prefixRevision).empty());
    const auto appended = store.observe(page, &error, prefixRevision);
    CHECK(nj::getBool(appended, "complete"));
    const auto pages = nj::getArrayOrEmpty(appended, "items");
    CHECK(pages.at(0) == nj::getArrayOrEmpty(prefix, "items").at(0) && pages.at(1) == nj::getArrayOrEmpty(prefix, "items").at(1));
    CHECK(pages.at(0)["occurrence_id"] != pages.at(1)["occurrence_id"]);
    CHECK(store.observe(detail(Array::array({first}), 1, false, "three"), nullptr, prefixRevision).empty());
    CHECK(store.observe(page, nullptr, complete).empty());
    CHECK(store.read(nj::getString(prefix, "id"))["revision"] == appended["revision"]);
    CHECK(store.observe(page, &error, prefixRevision)["revision"] == appended["revision"]);
    CHECK(nj::getArrayOrEmpty(store.observe(page), "items").at(0) != pages.at(0));

    ExtensionPlaylistDetail remote;
    remote.playlistId = "P";
    remote.title = "Remote";
    remote.revision = "provider-revision";
    remote.collectionKind = "finite";
    remote.ordering = "manual";
    remote.items.push_back({"T", "first", {}, 1711111111234LL});
    CHECK(store.preserveRemote("extension", "one", 4, "music", remote).empty());
    remote.complete = true;
    remote.nextCursor = "next";
    CHECK(store.preserveRemote("extension", "one", 4, "music", remote).empty());
    remote.nextCursor.clear();
    const auto recovery = store.preserveRemote("extension", "one", 4, "music", remote, &error);
    CHECK(nj::getBool(recovery, "recovery") && nj::getString(recovery, "id") == id && nj::getString(recovery, "ordering") == "manual");
    CHECK(nj::getString(store.read(id, nj::getString(recovery, "revision")), "provider_revision") == remote.revision);
    CHECK(store.read(id)["revision"] == edit["revision"]);

    const auto output = store.exportMzt(id, complete, &error);
    CHECK(output == exact);
    const auto parsed = records(output);
    const auto *header = nth(parsed, "header");
    CHECK(header && md::textMember(*header, "ordering") == "newest-first" && md::textMember(*header, "history") == "full");
    CHECK(md::textMember(*header, "revision") == complete);
    const auto &sources = md::items(md::member(header, "sources"));
    CHECK(sources.size() == 2 && md::textMember(sources[0], "key") == "P" && md::textMember(sources[0], "account") == "one");
    CHECK(!md::member(nth(parsed, "version"), "after_revision"));
    CHECK(integer(nth(parsed, "version", 1), "after_revision") == 0 && !nth(parsed, "version", 2));
    CHECK(md::text(md::member(nth(parsed, "revision"), "cause")) == "first-source-version");
    CHECK(md::text(md::member(nth(parsed, "revision", 1), "cause")) == "apply");
    const auto &changes = md::items(md::member(nth(parsed, "proposal"), "changes"));
    CHECK(changes.size() == 2 && md::textMember(changes[0], "kind") == "addition" && integer(&changes[1], "applied") == 1);
    CHECK(md::items(md::member(nth(parsed, "baseline"), "order")).size() == 3);
    CHECK(md::text(md::member(nth(parsed, "binding"), "baseline_revision")) == complete);
    CHECK(md::text(md::member(nth(parsed, "binding"), "account")) == "one");
    const auto *place = md::member(parsed[1], "occurrence");
    CHECK(place && md::textMember(*place, "id") == nj::getString(rows.at(0), "occurrence_id"));
    const auto *date = md::member(md::member(place, "source"), "added_at_ms");
    CHECK(date && std::get<std::uint64_t>(date->data) == 1711111111234ULL);
    CHECK(md::text(md::member(md::member(parsed[3], "occurrence"), "status")) == "missing");
    const auto &dates = md::items(md::member(nth(parsed, "trace"), "added_at"));
    CHECK(dates.size() == 2 && integer(&dates[0], "position") == 1 && integer(&dates[1], "version") == 1);
    CHECK(integer(&dates[0], "utc") == 1711111111234LL && !md::member(nth(parsed, "trace", 1), "added_at"));
    const auto part = records(store.exportMzt(id, partial));
    CHECK(md::member(nth(part, "header"), "partial") && !nth(part, "version", 1));
    CHECK(nth(part, "binding") && !md::member(nth(part, "binding"), "baseline_revision"));
    CHECK(md::text(md::member(nth(part, "version"), "id")) == md::text(md::member(nth(parsed, "version"), "id")));
    const auto empty = records(store.exportMzt(id, nj::getString(cleared, "revision")));
    CHECK(nth(empty, "former", 2) && !nth(empty, "occurrence") && !nth(empty, "revision", 3));
    CHECK(integer(nth(empty, "version", 4), "after_revision") == 1);
    const auto &episodes = md::items(md::member(nth(empty, "trace"), "episodes"));
    CHECK(episodes.size() == 1 && integer(&episodes[0], "closed") == 2);
    const auto edited = store.exportMzt(id, {}, &error);
    CHECK(!edited.empty() && edited == ObservedPlaylists(profile).exportMzt(id));
    const std::string bytes = decodeBase64ToString(nj::getString(edited, "mzt_base64"));
    CHECK(bytes.find("provider-revision") == std::string::npos
        && bytes.find("temporary") == std::string::npos
        && bytes.find("source_generation") == std::string::npos);
    const auto local = records(edited);
    CHECK(md::text(md::member(nth(local, "revision", 4), "cause")) == "reorder");
    CHECK(integer(nth(local, "version", 7), "after_revision") == 4 && !nth(local, "revision", 5));
    CHECK(md::text(md::member(nth(local, "binding"), "baseline_revision")) == nj::getString(refreshed, "revision"));
    CHECK(md::text(md::member(nth(local, "occurrence"), "id")) == nj::getString(base[2], "occurrence_id"));
    const auto backup = store.exportMzt(id, nj::getString(recovery, "revision"));
    CHECK(arrayContains(nj::getArrayOrEmpty(backup, "losses"), "history-omitted") && !nth(records(backup), "revision"));
    const auto copy = records(store.exportMzt(nj::getString(recovered, "id")));
    CHECK(md::text(md::member(nth(copy, "header"), "history")) == "orders");
    CHECK(md::text(md::member(nth(copy, "revision"), "cause")) == "snapshot" && !nth(copy, "binding"));
    auto unknown = detail(Array::array({first}), 1, false, "four");
    unknown["ordering"] = "unexpected";
    unknown.erase("collection_kind");
    const auto segment = store.observe(unknown, &error);
    CHECK(!nj::getBool(segment, "complete"));
    const auto exported = store.exportMzt(nj::getString(segment, "id"), {}, &error);
    CHECK(arrayContains(nj::getArrayOrEmpty(exported, "losses"), "ordering-omitted"));
    CHECK(!md::member(md::member(records(exported)[0], "header"), "ordering"));

    // A cumulative second page repeats the first 150 rows, including dates.
    // Only the new rows can supply fresh evidence at this boundary.
    Array large = Array::array();
    for (int i = 0; i < 150; ++i) large.push_back(i == 0 ? first : track(std::to_string(i)));
    const auto pageStart = store.observe(detail(large, 152, true, "paged"), &error);
    const auto paged = nj::getString(pageStart, "id");
    CHECK(nj::getString(pageStart, "account") == "paged" && nj::getString(pageStart, "connection_id") == "conn-paged");
    large.push_back(missing);
    large.push_back(second);
    const auto tail = detail(large, 152, false, "paged");
    const auto end = store.observe(tail, &error, nj::getString(pageStart, "revision"));
    const auto pageId = nj::getString(end, "revision");
    CHECK(!pageId.empty() && nj::getBool(end, "complete"));
    const auto replay = store.exportMzt(paged, pageId, &error);
    CHECK(!replay.empty() && nj::getInt(nj::getObjectOrEmpty(replay, "coverage"), "unbound") == 152);
    CHECK(store.observe(tail, &error, nj::getString(pageStart, "revision")) == end);
    CHECK(store.history(paged).size() == 2 && replay == ObservedPlaylists(profile).exportMzt(paged, pageId));
    const auto pagedDoc = records(replay);
    CHECK(nth(pagedDoc, "occurrence", 151) && !nth(pagedDoc, "occurrence", 152));
    const auto &segments = md::items(md::member(nth(pagedDoc, "revision", 1), "order"));
    CHECK(segments.size() == 3 && md::items(&segments[0]).size() == 2);
    CHECK(std::get<std::uint64_t>(md::items(&segments[0])[1].data) == 150);
    CHECK(md::items(md::member(nth(pagedDoc, "trace"), "added_at")).size() == 1);

    auto undated = first;
    undated.erase("added_at_ms");
    const auto shortPage = store.observe(detail(Array::array({undated}), 152, true, "paged"), &error);
    CHECK(nj::getArrayOrEmpty(shortPage, "items")[0]["added_at_ms"] == first["added_at_ms"]);
    CHECK(!store.observe(tail, &error, nj::getString(shortPage, "revision")).empty());
    CHECK(nj::getString(store.read(paged), "revision") == pageId);
    const auto confirmed = records(store.exportMzt(paged));
    CHECK(nth(confirmed, "version", 3) && !nth(confirmed, "revision", 2));
    CHECK(md::items(md::member(nth(confirmed, "trace"), "added_at")).size() == 1);
    auto changedOrder = detail(Array::array({first, second}), 2, false, "edits");
    const auto initial = store.observe(changedOrder);
    const auto editable = nj::getString(initial, "id");
    changedOrder["ordering"] = "manual";
    const auto manual = store.observe(changedOrder, &error);
    const auto removed = store.commit(editable, nj::getString(manual, "revision"), Array::array({nj::getArrayOrEmpty(manual, "items")[1]}), &error);
    CHECK(!removed.empty());
    const auto reduced = records(store.exportMzt(editable, {}, &error));
    CHECK(md::text(md::member(nth(reduced, "revision", 1), "cause")) == "ordering");
    CHECK(md::text(md::member(nth(reduced, "revision", 1), "previous")) == "newest-first");
    CHECK(md::text(md::member(nth(reduced, "revision", 2), "cause")) == "remove");
    CHECK(integer(nth(reduced, "revision", 2), "occurrence") == 1 && nth(reduced, "former"));
    const auto afterRemoval = store.observe(changedOrder, &error);
    CHECK(!afterRemoval.empty() && afterRemoval["revision"] != manual["revision"]);
    CHECK(store.observe(changedOrder, &error)["revision"] == afterRemoval["revision"]);
    changedOrder["items"] = Array::array({second, first});
    CHECK(!store.observe(changedOrder, &error).empty());
    const auto rebound = records(store.exportMzt(editable, {}, &error));
    const auto &reopened = md::items(md::member(nth(rebound, "trace", 1), "episodes"));
    CHECK(reopened.size() == 2 && integer(&reopened[0], "closed") == 2 && integer(&reopened[1], "version") == 2);
    CHECK(integer(nth(rebound, "version", 2), "after_revision") == 2 && integer(nth(rebound, "version", 3), "after_revision") == 2);
    CHECK(!nth(rebound, "proposal") && !nth(rebound, "revision", 3));
    CHECK(!store.commit(editable, nj::getString(removed, "revision"), Array::array({nj::getArrayOrEmpty(removed, "items")[0], track("new")})).empty());
    const auto unsupported = store.exportMzt(editable, {}, &error);
    CHECK(arrayContains(nj::getArrayOrEmpty(unsupported, "losses"), "history-omitted"));
    const auto snapshot = records(unsupported);
    CHECK(nth(snapshot, "occurrence", 1) && !nth(snapshot, "revision") && !nth(snapshot, "binding"));

    const auto ordered = store.observe(detail(all, 3, false, "rotation"));
    const auto rotated = store.observe(detail(Array::array({missing, first, second}), 3, false, "rotation"));
    CHECK(ordered["id"] == rotated["id"] && ordered["revision"] != rotated["revision"]);
    const auto rotation = records(store.exportMzt(nj::getString(rotated, "id")));
    const auto &moves = md::items(md::member(nth(rotation, "proposal"), "changes"));
    CHECK(moves.size() == 1 && md::textMember(moves[0], "kind") == "move" && integer(&moves[0], "occurrence") == 0);

    // A schema 1 payload is a compressed array with no saved-head boundary.
    // A subsequent write must not manufacture a boundary for the older row.
    AppPaths::Profile old;
    old.data = temp.filePathString("legacy");
    ObservedPlaylists legacy(old);
    const auto original = legacy.observe(detail(Array::array({first}), 1));
    const auto oldId = nj::getString(original, "id");
    const auto compressed = nj::zlibCompressPrefixed(nj::getArrayOrEmpty(original, "items").dump(), 1);
    sqlite3 *db = nullptr;
    CHECK(sqlite3_open_v2((old.data + "/observed-playlists.sqlite").c_str(),
              &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
    const std::string downgrade = "PRAGMA user_version=1; UPDATE versions SET items=x'" + nj::toHex(compressed) + "'";
    CHECK(sqlite3_exec(db, downgrade.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
    CHECK(sqlite3_close(db) == SQLITE_OK);
    CHECK(legacy.read(oldId) == original);
    CHECK(arrayContains(nj::getArrayOrEmpty(legacy.exportMzt(oldId), "losses"), "history-omitted"));
    CHECK(!legacy.observe(detail(all, 3), &error).empty());
    CHECK(legacy.read(oldId, nj::getString(original, "revision"))["items"] == original["items"]);
    CHECK(arrayContains(nj::getArrayOrEmpty(legacy.exportMzt(oldId), "losses"), "history-omitted"));

    const auto start = store.observe(detail(all, 3, false, "follow"), &error);
    const auto followId = nj::getString(start, "id");
    const auto localHead = store.commit(followId, nj::getString(start, "revision"),
        nj::getArrayOrEmpty(start, "items"), &error, "Pinned");
    const auto pinnedId = nj::getString(localHead, "revision");
    const auto shortRead = store.observe(detail(Array::array({first}), 3, true, "follow"), &error);
    CHECK(store.follow(followId, pinnedId, nj::getString(shortRead, "revision"), &error).empty());
    const auto observed = store.observe(detail(Array::array({second}), 1, false, "follow"), &error);
    const auto fullId = nj::getString(observed, "revision");
    CHECK(store.follow(followId, pinnedId, nj::getString(start, "revision"), &error).empty());
    CHECK(store.follow(followId, fullId, fullId, &error).empty());
    const auto followed = store.follow(followId, pinnedId, fullId, &error);
    CHECK(followed["items"] == observed["items"] && !nj::getBool(followed, "local"));
    CHECK(nj::getString(store.read(followId, pinnedId), "title") == "Pinned");
    CHECK(!store.observe(detail(all, 3, false, "follow"), &error).empty());
    CHECK(nj::getInt(store.read(followId), "count") == 3);
    try {
        verifyArtwork();
    } catch (const d::detail::Failure &failure) {
        std::fprintf(stderr, "%s\n", failure.error.detail.c_str());
        return 1;
    } catch (const std::exception &failure) {
        std::fprintf(stderr, "%s\n", failure.what());
        return 1;
    }
    return 0;
}
