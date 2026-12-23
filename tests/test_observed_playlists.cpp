#include "musicdata/TransformRecords.h"
#include "domain/DomainStoreFixture.h"
#include "domain/ProcessCoordinator.h"
#include "musicdata/TypeId.h"
#include "runtime/ObservedExport.h"
#include <QTimer>
#include "extensions/ExtensionTypes.h"
#include "musicdata/DocumentReader.h"
#include "musicdata/ReaderRules.h"
#include "runtime/ObservedPlaylists.h"

#include "TestJsonQt.h"
#include "native/Json.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QFile>
#include <QTemporaryDir>

#include <sqlite3.h>
#include <sstream>

namespace {
using namespace Qt::StringLiterals;
using Object = muzaiten::native::Json;
using Array = muzaiten::native::Json;
namespace md = muzaiten::musicdata;
namespace jsonqt = muzaiten::jsonqt;

bool arrayContains(const Array &arr, std::string_view value)
{
    if (!arr.is_array()) return false;
    for (const auto &item : arr) {
        if (item.is_string() && item.get_ref<const std::string &>() == value) return true;
    }
    return false;
}

Object track(QString occurrence)
{
    return Object{{"kind", "track"}, {"title", "A"}, {"artist", "Artist"}, {"release", Object{{"title", "Album"}}},
                  {"duration_ms", 105000}, {"occurrence_key", jsonqt::jstr(occurrence)}, {"playable", "playable"},
                  {"source", Object{{"service", "music"}, {"item", "track"}, {"key", "T"}}},
                  {"artwork", Object{{"handle", "temporary"}}}, {"delivering_key", "temporary"}};
}

Object detail(Array items, int total, bool more = false, QString account = u"one"_s, int generation = 3)
{
    return Object{{"kind", "item"}, {"collection_kind", "finite"}, {"ordering", "newest-first"},
                  {"account_pin", jsonqt::jstr(account)},
                  {"session", Object{{"extension_id", "extension"}, {"connection_id", jsonqt::jstr("conn-" + account)},
                                     {"connection_generation", generation}, {"process_generation", 42}}},
                  {"item", Object{{"kind", "playlist"}, {"title", "My playlist"},
                                  {"source", Object{{"service", "music"}, {"item", "playlist"}, {"key", "P"}}}}},
                  {"items", std::move(items)}, {"total_count", total}, {"has_more", more},
                  {"next_cursor", more ? "temporary" : ""}};
}

std::vector<md::Value> records(const Object &output)
{
    auto bytes = QByteArray::fromBase64(jsonqt::qstr(output, "mzt_base64").toLatin1());
    std::istringstream stream(bytes.toStdString());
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
    for (const auto &record : doc)
        if (const auto *value = md::member(record, kind); value && index-- == 0) return value;
    return nullptr;
}

qint64 integer(const md::Value *record, std::string_view key)
{
    const auto *value = md::get<std::uint64_t>(md::member(record, key));
    return value ? qint64(*value) : -1;
}
namespace d = muzaiten::domain;

template<class T, class Start>
T await(Start start)
{
    std::optional<d::CoreResult<T>> result;
    QEventLoop loop;
    start([&](d::CoreResult<T> value) { result.emplace(std::move(value)); loop.quit(); });
    if (!result) {
        QTimer::singleShot(10000, &loop, &QEventLoop::quit);
        loop.exec();
    }
    if (!result) throw std::runtime_error("Timed out waiting for import");
    return d::detail::checkedResult(std::move(*result));
}

void verifyArtwork()
{
    using namespace md;
    using d::detail::checkedResult;
    const auto check = [](bool ok, const QString &why) {
        if (!ok) throw std::runtime_error(why.toStdString());
    };
    QTemporaryDir root;
    check(root.isValid(), "Fixture directory");
    const auto profileFor = [&](QString sub) {
        AppPaths::Profile profile;
        profile.root = root.filePath(sub).toStdString();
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
    QFile selected(QString::fromStdString(profile.data + "/generations/selected.cbor"));
    check(selected.open(QIODevice::NewOnly | QIODevice::WriteOnly)
          && selected.setPermissions(QFile::ReadOwner | QFile::WriteOwner)
          && selected.write(reinterpret_cast<const char *>(raw.data()), qint64(raw.size())) == qint64(raw.size()),
          "Could not pin fixture generation");
    selected.close();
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
    const Bytes palette{1,0,0,0,0,0,0,4,0}, pdq(33, 0x55);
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
        if (catalogue) value = std::move(locator);
        else {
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

    auto row = [](QString key, QString scope) {
        auto item = track(key);
        item["source"] = Object{{"service", "music"}, {"item", "track"}, {"key", "T"}, {"scope", jsonqt::jstr(scope)}};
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
    const auto id = muzaiten::native::getString(observed, "id"), revision = muzaiten::native::getString(observed, "revision");
    const auto out = store.exportMzt(id, revision, &error);
    check(!out.empty(), QString::fromStdString(error));
    const auto doc = records(out);
    const auto coverage = jsonqt::fieldObject(out, "coverage");
    check(jsonqt::intField(coverage, "matched") == 3 && jsonqt::intField(coverage, "unbound") == 1 && jsonqt::intField(coverage, "excluded") == 1
        && jsonqt::intField(coverage, "pdq") == 3 && jsonqt::intField(coverage, "palette") == 3 && jsonqt::intField(coverage, "placeholder") == 3,
        jsonqt::toJsonQString(coverage));
    check(nth(doc, "artwork") && !nth(doc, "artwork", 1) && nth(doc, "evidence", 1)
        && !nth(doc, "evidence", 2) && nth(doc, "link") && !nth(doc, "link", 1), "Wrong artwork closure");
    for (int i = 0; i < 5; ++i) {
        const auto *place = nth(doc, "occurrence", i);
        check(place && textMember(*place, "id") == jsonqt::qstr(jsonqt::fieldArray(observed, "items").at(static_cast<size_t>(i)), "occurrence_id").toStdString()
              && textMember(*place, "status") == (i < 3 ? "resolved" : "unresolved")
              && textMember(*place, "bound_to") == (i < 2 ? pub : i == 2 ? priv : ""), "Wrong occurrence linkage");
    }
    const auto file = root.filePath("private.mzt");
    check(ObservedExport::publish(out, file.toStdString()), "Cannot publish private file");
    check(readMztForImport(file.toStdString()).carrier == Carrier::Mzt, "Native ingress");
    const auto destination = checkedResult(d::HistoryPath::checked(profileFor("receiver"), d::GenerationId::mint()));
    muzaiten::test::ProcessCoordinator importer;
    await<void>([&](auto ready) {
        importer = muzaiten::test::makeProcessCoordinator(destination, d::DomainOpen::InitializePair, ready);
    });
    const auto imported = await<d::PortableImportOutcome>([&](auto reply) {
        checkedResult(importer->submit(importer->aliveToken(), d::ImportPortable{file.toStdString(), {}}, reply));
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
    check(!shared.empty(), QString::fromStdString(error));
    const auto portable = records(shared);
    check(nth(portable, "evidence") && !nth(portable, "evidence", 1)
        && textMember(*nth(portable, "evidence"), "id") == publicEvidence && nth(portable, "link")
        && !nth(portable, "binding"), "Share leaked private evidence or dropped catalogue image");
    const auto bytes = QByteArray::fromBase64(jsonqt::qstr(shared, "mzt_base64").toLatin1());
    check(!bytes.contains("private-image-key") && !bytes.contains("secret") && !bytes.contains("artwork_receipt")
        && !bytes.contains("conn-one"), "Disallowed source");
    const auto plain = store.exportMzt(id, revision, &error, true);
    check(!plain.empty() && !nth(records(plain), "artwork"), QString::fromStdString(error));
    const auto other = store.observe(detail(Array::array({c}), 1, false, "another"), &error);
    check(jsonqt::intField(jsonqt::fieldObject(store.exportMzt(muzaiten::native::getString(other, "id")), "coverage"), "unbound") == 1, "Cross-account artwork");
    const auto pending = row("pending", "public");
    auto pinned = pending;
    pinned["artwork"] = Object{{"sha256", jsonqt::jstr(QString("02").repeated(32))}};
    const auto later = store.observe(detail(Array::array({pinned}), 1), &error);
    const auto pendingRevision = muzaiten::native::getString(later, "revision");
    check(jsonqt::intField(jsonqt::fieldObject(store.exportMzt(id, pendingRevision), "coverage"), "pending") == 1, "Unpinned replacement");
    const auto art2 = mint("artwork");
    seed(RecordKind::Artwork, idBody(art2));
    image(art2, pub, 2, false);
    link(rec, "depicted-by", art2);
    const auto unsignedFile = store.exportMzt(id, pendingRevision, &error);
    check(jsonqt::intField(jsonqt::fieldObject(unsignedFile, "coverage"), "pending") == 1 && nth(records(unsignedFile), "artwork"),
        "Unsigned observation");
    const auto unsignedSnapshot = store.observe(detail(Array::array({pinned}), 1), &error);
    image(art2, pub, 2, true);
    check(jsonqt::intField(jsonqt::fieldObject(store.exportMzt(id, muzaiten::native::getString(unsignedSnapshot, "revision")), "coverage"), "pdq") == 1,
        "Unsigned snapshot lost the matching measurement");
    const auto signedFile = store.exportMzt(id, pendingRevision, &error);
    check(jsonqt::intField(jsonqt::fieldObject(signedFile, "coverage"), "placeholder") == 1, "Pinned late measurement");
    const auto ambiguous = store.observe(detail(Array::array({pending}), 1), &error);
    check(jsonqt::intField(jsonqt::fieldObject(store.exportMzt(id, muzaiten::native::getString(ambiguous, "revision")), "coverage"), "ambiguous") == 1,
        "Ambiguous edition was guessed");
    check(ObservedPlaylists(profile).exportMzt(id, revision, &error) == out, "Historical cover drift");
    const auto copy = store.fork("Recovered copy", jsonqt::fieldArray(store.read(id, revision), "items"), &error);
    check(jsonqt::fieldObject(store.exportMzt(muzaiten::native::getString(copy, "id")), "coverage") == coverage, "Recovery lost evidence");
    auto changed = jsonqt::fieldArray(copy, "items").at(2);
    changed["source_account"] = "another";
    const auto wrongOwner = store.fork("Different owner", Array::array({changed}), &error);
    check(!nth(records(store.exportMzt(muzaiten::native::getString(wrongOwner, "id"))), "artwork"), "Reused foreign receipt");
    ExtensionPlaylistDetail remote;
    remote.playlistId = "remote";
    remote.title = "Recovery";
    remote.revision = "remote-version";
    remote.complete = true;
    remote.collectionKind = "finite";
    remote.totalCount = 1;
    remote.items.push_back(ExtensionPlaylistItem{"T", "recovery", {}, {}});
    const auto recovery = store.preserveRemote("extension", "one", 3, "music", remote, &error);
    const auto backup = store.exportMzt(muzaiten::native::getString(recovery, "id"), muzaiten::native::getString(recovery, "revision"), &error);
    check(!backup.empty() && jsonqt::intField(jsonqt::fieldObject(backup, "coverage"), "matched") == 1
        && textMember(*nth(records(backup), "occurrence"), "bound_to") == priv, "Recovery binding");
    check(selected.remove(), "Could not detach fixture generation");
    check(store.exportMzt(id, revision, &error) == out, "Sealed evidence depends on live Core");

    Array many = Array::array();
    for (int i = 0; i < 5000; ++i) {
        auto item = track(QString::number(i));
        QString title;
        for (int block = 0; block < 8; ++block)
            title += QString::fromLatin1(QCryptographicHash::hash(QByteArray::number(i * 8 + block),
                QCryptographicHash::Sha256).toHex());
        item["title"] = jsonqt::jstr(title);
        many.push_back(std::move(item));
    }
    const auto large = store.fork("Large", many, &error);
    const auto largeId = muzaiten::native::getString(large, "id"), largeRevision = muzaiten::native::getString(large, "revision");
    check(!largeId.empty() && store.exportMzt(largeId, largeRevision, &error).empty()
          && error.contains(".mzt"), "Oversized inline reply accepted");
    const auto destinationFile = root.filePath("large.mzt");
    const auto written = store.exportMzt(largeId, largeRevision, &error, false, false, destinationFile.toStdString());
    check(jsonqt::boolField(written, "written") && !written.contains("mzt_base64")
        && jsonqt::toJsonBytes(written).size() < 1024 && QFileInfo(destinationFile).size() > 768 * 1024
        && readMztForImport(destinationFile.toStdString()).carrier == Carrier::Mzt, QString::fromStdString(error));
}
} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    std::string error;
#define CHECK(condition) do { if (!(condition)) { qCritical("Line %d: %s (%s)", __LINE__, #condition, error.c_str()); return 1; } } while (false)
    QTemporaryDir temp;
    CHECK(temp.isValid());
    AppPaths::Profile profile;
    profile.data = temp.filePath("data").toStdString();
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
        CHECK(!QFile::exists(QString::fromStdString(profile.data)));
        auto card = detail(all, 3);
        card["kind"] = "page";
        CHECK(store.observe(card).empty() && !QFile::exists(QString::fromStdString(profile.data)));
        const auto seen = store.observe(detail(Array::array({first}), 3, true), &error);
        CHECK(!seen.empty() && !jsonqt::boolField(seen, "complete"));
        id = muzaiten::native::getString(seen, "id");
        partial = muzaiten::native::getString(seen, "revision");
        CHECK(!id.empty() && !partial.empty());
    }

    ObservedPlaylists store(profile);
    CHECK(muzaiten::native::getString(store.lookup("music", "one", "P", &error), "revision") == partial);
    CHECK(store.lookup("music", "two", "P").empty());
    CHECK(store.lookup("other", "one", "P").empty());
    CHECK(store.lookup("music", "one", "Q").empty());
    CHECK(muzaiten::native::getString(store.observe(detail(Array::array({second}), 1, false, "two")), "id") != id);
    CHECK(store.list().size() == 2 && !store.list().front().contains("items"));
    const auto saved = store.observe(detail(all, 3), &error);
    const auto complete = muzaiten::native::getString(saved, "revision");
    CHECK(jsonqt::boolField(saved, "complete") && muzaiten::native::getString(saved, "id") == id && partial != complete);
    const auto rows = jsonqt::fieldArray(saved, "items");
    CHECK(rows.size() == 3);
    CHECK(rows.at(0)["occurrence_id"] != rows.at(1)["occurrence_id"]);
    CHECK(rows.at(0)["occurrence_id"] == jsonqt::fieldArray(store.read(id, partial), "items").at(0)["occurrence_id"]);
    CHECK(!rows.at(1).contains("added_at_ms"));
    CHECK(!jsonqt::toJsonBytes(saved).contains("temporary") && !saved.contains("session"));
    CHECK(muzaiten::native::getString(store.observe(detail(all, 3)), "revision") == complete);
    CHECK(store.history(id).size() == 2);
    auto conflict = detail(all, 3);
    conflict["account_pin"] = "two";
    CHECK(store.observe(conflict).empty());
    conflict["session"] = Object{{"extension_id", "different"}, {"connection_id", "c"}, {"connection_generation", 1}};
    CHECK(store.observe(conflict).empty());
    const auto exact = store.exportMzt(id, {}, &error);
    CHECK(!exact.empty() && arrayContains(jsonqt::fieldArray(exact, "losses"), "artwork-unbound"));
    CHECK(muzaiten::native::getString(store.commit(id, complete, rows, &error), "revision") == complete);
    CHECK(store.history(id).size() == 2 && !jsonqt::boolField(store.read(id), "local"));
    CHECK(store.observe(detail(Array::array({first, first}), 2)).empty());
    CHECK(store.observe(detail(all, 3, false, "one", 2)).empty());
    CHECK(store.observe(detail(all, 3, false, "", 4)).empty());
    CHECK(muzaiten::native::getString(store.read(id), "revision") == complete);
    auto reopenedDetail = detail(Array::array({second}), 3, false, "one", 4);
    const auto partialAgain = store.observe(reopenedDetail);
    CHECK(muzaiten::native::getString(partialAgain, "id") == id && jsonqt::intField(partialAgain, "generation") == 4 && !jsonqt::boolField(partialAgain, "complete"));
    reopenedDetail.erase("total_count");
    CHECK(!jsonqt::boolField(store.observe(reopenedDetail), "complete"));
    CHECK(muzaiten::native::getString(store.read(id), "revision") == complete);
    CHECK(store.observe(detail(Array::array(), 0)).empty());
    const auto cleared = store.observe(detail(Array::array(), 0, false, "one", 4), &error);
    CHECK(jsonqt::boolField(cleared, "complete") && jsonqt::intField(store.read(id), "count", -1) == 0);
    CHECK(jsonqt::fieldArray(store.read(id, complete), "items") == rows);
    CHECK(store.read(id, "wrong").empty());
    const auto recovered = store.fork("Recovered", rows, &error);
    CHECK(muzaiten::native::getString(recovered, "id") != id && jsonqt::boolField(recovered, "independent") && jsonqt::qstr(recovered, "account").isEmpty());
    CHECK(jsonqt::int64Field(jsonqt::fieldArray(recovered, "items").at(0), "added_at_ms") == 1711111111234LL);
    CHECK(store.fork("  ", rows).empty());
    CHECK(store.commit(id, complete, rows).empty());

    const auto refreshed = store.observe(detail(all, 3, false, "one", 4), &error);
    const auto base = jsonqt::fieldArray(refreshed, "items");
    CHECK(base.size() == 3);
    const auto edit = store.commit(id, muzaiten::native::getString(refreshed, "revision"),
                                  Array::array({base.at(2), base.at(0), base.at(1)}), &error, "Edited");
    CHECK(jsonqt::boolField(edit, "local") && jsonqt::qstr(edit, "title") == "Edited"_L1);
    CHECK(jsonqt::fieldArray(edit, "items").front() == base.at(2));
    CHECK(store.commit(id, muzaiten::native::getString(refreshed, "revision"), Array::array()).empty());
    const auto incoming = store.observe(detail(Array::array({second}), 1, false, "one", 4), &error);
    const auto pinned = ObservedPlaylists(profile).read(id);
    CHECK(pinned["revision"] == edit["revision"] && pinned["latest_observation"] == incoming["revision"]);
    CHECK(jsonqt::fieldArray(store.read(id, muzaiten::native::getString(incoming, "revision")), "items").size() == 1);
    auto mix = detail(Array::array({track(""), track("")}), 2, false, "two");
    mix["detail_dynamic"] = true;
    const auto observedMix = store.observe(mix, &error);
    CHECK(!jsonqt::boolField(observedMix, "complete") && jsonqt::qstr(observedMix, "collection_kind") == "generated"_L1);
    CHECK(jsonqt::fieldArray(observedMix, "items").size() == 2);
    CHECK(store.observe(mix)["revision"] == observedMix["revision"]);
    CHECK(store.history(muzaiten::native::getString(observedMix, "id")).size() == 2);

    const auto prefix = store.observe(detail(Array::array({track(""), track("")}), 3, true, "three"), &error);
    const auto prefixRevision = muzaiten::native::getString(prefix, "revision");
    const auto page = detail(Array::array({track(""), track(""), first}), 3, false, "three");
    auto different = page;
    different["session"] = Object{{"extension_id", "extension"}, {"connection_id", "fresh"}, {"connection_generation", 3}};
    CHECK(store.observe(different, nullptr, prefixRevision).empty());
    CHECK(store.observe(detail(Array::array({track(""), track(""), first}), 3, false, "three", 4), nullptr, prefixRevision).empty());
    const auto appended = store.observe(page, &error, prefixRevision);
    CHECK(jsonqt::boolField(appended, "complete"));
    const auto pages = jsonqt::fieldArray(appended, "items");
    CHECK(pages.at(0) == jsonqt::fieldArray(prefix, "items").at(0) && pages.at(1) == jsonqt::fieldArray(prefix, "items").at(1));
    CHECK(pages.at(0)["occurrence_id"] != pages.at(1)["occurrence_id"]);
    CHECK(store.observe(detail(Array::array({first}), 1, false, "three"), nullptr, prefixRevision).empty());
    CHECK(store.observe(page, nullptr, complete).empty());
    CHECK(store.read(muzaiten::native::getString(prefix, "id"))["revision"] == appended["revision"]);
    CHECK(store.observe(page, &error, prefixRevision)["revision"] == appended["revision"]);
    CHECK(jsonqt::fieldArray(store.observe(page), "items").at(0) != pages.at(0));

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
    CHECK(jsonqt::boolField(recovery, "recovery") && muzaiten::native::getString(recovery, "id") == id && jsonqt::qstr(recovery, "ordering") == "manual"_L1);
    CHECK(muzaiten::native::getString(store.read(id, muzaiten::native::getString(recovery, "revision")), "provider_revision") == remote.revision);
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
    CHECK(place && md::textMember(*place, "id") == jsonqt::qstr(rows.at(0), "occurrence_id").toStdString());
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
    const auto empty = records(store.exportMzt(id, muzaiten::native::getString(cleared, "revision")));
    CHECK(nth(empty, "former", 2) && !nth(empty, "occurrence") && !nth(empty, "revision", 3));
    CHECK(integer(nth(empty, "version", 4), "after_revision") == 1);
    const auto &episodes = md::items(md::member(nth(empty, "trace"), "episodes"));
    CHECK(episodes.size() == 1 && integer(&episodes[0], "closed") == 2);
    const auto edited = store.exportMzt(id, {}, &error);
    CHECK(!edited.empty() && edited == ObservedPlaylists(profile).exportMzt(id));
    const auto bytes = QByteArray::fromBase64(jsonqt::qstr(edited, "mzt_base64").toLatin1());
    CHECK(!bytes.contains("provider-revision") && !bytes.contains("temporary") && !bytes.contains("source_generation"));
    const auto local = records(edited);
    CHECK(md::text(md::member(nth(local, "revision", 4), "cause")) == "reorder");
    CHECK(integer(nth(local, "version", 7), "after_revision") == 4 && !nth(local, "revision", 5));
    CHECK(md::text(md::member(nth(local, "binding"), "baseline_revision")) == jsonqt::qstr(refreshed, "revision").toStdString());
    CHECK(md::text(md::member(nth(local, "occurrence"), "id")) == jsonqt::qstr(base[2], "occurrence_id").toStdString());
    const auto backup = store.exportMzt(id, muzaiten::native::getString(recovery, "revision"));
    CHECK(arrayContains(jsonqt::fieldArray(backup, "losses"), "history-omitted") && !nth(records(backup), "revision"));
    const auto copy = records(store.exportMzt(muzaiten::native::getString(recovered, "id")));
    CHECK(md::text(md::member(nth(copy, "header"), "history")) == "orders");
    CHECK(md::text(md::member(nth(copy, "revision"), "cause")) == "snapshot" && !nth(copy, "binding"));
    auto unknown = detail(Array::array({first}), 1, false, "four");
    unknown["ordering"] = "unexpected";
    unknown.erase("collection_kind");
    const auto segment = store.observe(unknown, &error);
    CHECK(!jsonqt::boolField(segment, "complete"));
    const auto exported = store.exportMzt(muzaiten::native::getString(segment, "id"), {}, &error);
    CHECK(arrayContains(jsonqt::fieldArray(exported, "losses"), "ordering-omitted"));
    CHECK(!md::member(md::member(records(exported)[0], "header"), "ordering"));

    // A cumulative second page repeats the first 150 rows, including dates.
    // Only the new rows can supply fresh evidence at this boundary.
    Array large = Array::array();
    for (int i = 0; i < 150; ++i) large.push_back(i == 0 ? first : track(QString::number(i)));
    const auto pageStart = store.observe(detail(large, 152, true, "paged"), &error);
    const auto paged = muzaiten::native::getString(pageStart, "id");
    CHECK(jsonqt::qstr(pageStart, "account") == "paged" && jsonqt::qstr(pageStart, "connection_id") == "conn-paged");
    large.push_back(missing);
    large.push_back(second);
    const auto tail = detail(large, 152, false, "paged");
    const auto end = store.observe(tail, &error, muzaiten::native::getString(pageStart, "revision"));
    const auto pageId = muzaiten::native::getString(end, "revision");
    CHECK(!pageId.empty() && jsonqt::boolField(end, "complete"));
    const auto replay = store.exportMzt(paged, pageId, &error);
    CHECK(!replay.empty() && jsonqt::intField(jsonqt::fieldObject(replay, "coverage"), "unbound") == 152);
    CHECK(store.observe(tail, &error, muzaiten::native::getString(pageStart, "revision")) == end);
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
    CHECK(jsonqt::fieldArray(shortPage, "items")[0]["added_at_ms"] == first["added_at_ms"]);
    CHECK(!store.observe(tail, &error, muzaiten::native::getString(shortPage, "revision")).empty());
    CHECK(muzaiten::native::getString(store.read(paged), "revision") == pageId);
    const auto confirmed = records(store.exportMzt(paged));
    CHECK(nth(confirmed, "version", 3) && !nth(confirmed, "revision", 2));
    CHECK(md::items(md::member(nth(confirmed, "trace"), "added_at")).size() == 1);
    auto changedOrder = detail(Array::array({first, second}), 2, false, "edits");
    const auto initial = store.observe(changedOrder);
    const auto editable = muzaiten::native::getString(initial, "id");
    changedOrder["ordering"] = "manual";
    const auto manual = store.observe(changedOrder, &error);
    const auto removed = store.commit(editable, muzaiten::native::getString(manual, "revision"), Array::array({jsonqt::fieldArray(manual, "items")[1]}), &error);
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
    CHECK(!store.commit(editable, muzaiten::native::getString(removed, "revision"), Array::array({jsonqt::fieldArray(removed, "items")[0], track("new")})).empty());
    const auto unsupported = store.exportMzt(editable, {}, &error);
    CHECK(arrayContains(jsonqt::fieldArray(unsupported, "losses"), "history-omitted"));
    const auto snapshot = records(unsupported);
    CHECK(nth(snapshot, "occurrence", 1) && !nth(snapshot, "revision") && !nth(snapshot, "binding"));

    const auto ordered = store.observe(detail(all, 3, false, "rotation"));
    const auto rotated = store.observe(detail(Array::array({missing, first, second}), 3, false, "rotation"));
    CHECK(ordered["id"] == rotated["id"] && ordered["revision"] != rotated["revision"]);
    const auto rotation = records(store.exportMzt(muzaiten::native::getString(rotated, "id")));
    const auto &moves = md::items(md::member(nth(rotation, "proposal"), "changes"));
    CHECK(moves.size() == 1 && md::textMember(moves[0], "kind") == "move" && integer(&moves[0], "occurrence") == 0);

    // A schema 1 payload is a compressed array with no saved-head boundary.
    // A subsequent write must not manufacture a boundary for the older row.
    AppPaths::Profile old;
    old.data = temp.filePath("legacy").toStdString();
    ObservedPlaylists legacy(old);
    const auto original = legacy.observe(detail(Array::array({first}), 1));
    const auto oldId = muzaiten::native::getString(original, "id");
    const auto array = qCompress(jsonqt::toJsonBytes(jsonqt::fieldArray(original, "items")), 1);
    sqlite3 *db = nullptr;
    CHECK(sqlite3_open_v2((old.data + "/observed-playlists.sqlite").c_str(),
                          &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
    const auto downgrade = "PRAGMA user_version=1; UPDATE versions SET items=x'" + array.toHex() + "'";
    CHECK(sqlite3_exec(db, downgrade.constData(), nullptr, nullptr, nullptr) == SQLITE_OK);
    CHECK(sqlite3_close(db) == SQLITE_OK);
    CHECK(legacy.read(oldId) == original);
    CHECK(arrayContains(jsonqt::fieldArray(legacy.exportMzt(oldId), "losses"), "history-omitted"));
    CHECK(!legacy.observe(detail(all, 3), &error).empty());
    CHECK(legacy.read(oldId, muzaiten::native::getString(original, "revision"))["items"] == original["items"]);
    CHECK(arrayContains(jsonqt::fieldArray(legacy.exportMzt(oldId), "losses"), "history-omitted"));
    const auto start = store.observe(detail(all, 3, false, "follow"), &error);
    const auto followId = muzaiten::native::getString(start, "id");
    const auto localHead = store.commit(followId, muzaiten::native::getString(start, "revision"),
                                        jsonqt::fieldArray(start, "items"), &error, "Pinned");
    const auto pinnedId = muzaiten::native::getString(localHead, "revision");
    const auto shortRead = store.observe(detail(Array::array({first}), 3, true, "follow"), &error);
    CHECK(store.follow(followId, pinnedId, muzaiten::native::getString(shortRead, "revision"), &error).empty());
    const auto observed = store.observe(detail(Array::array({second}), 1, false, "follow"), &error);
    const auto fullId = muzaiten::native::getString(observed, "revision");
    CHECK(store.follow(followId, pinnedId, muzaiten::native::getString(start, "revision"), &error).empty());
    CHECK(store.follow(followId, fullId, fullId, &error).empty());
    const auto followed = store.follow(followId, pinnedId, fullId, &error);
    CHECK(followed["items"] == observed["items"] && !jsonqt::boolField(followed, "local"));
    CHECK(jsonqt::qstr(store.read(followId, pinnedId), "title") == "Pinned"_L1);
    CHECK(!store.observe(detail(all, 3, false, "follow"), &error).empty());
    CHECK(jsonqt::intField(store.read(followId), "count") == 3);
    try {
        verifyArtwork();
    } catch (const d::detail::Failure &failure) {
        qCritical() << failure.error.detail;
        return 1;
    } catch (const std::exception &failure) {
        qCritical() << failure.what();
        return 1;
    }
    return 0;
}
