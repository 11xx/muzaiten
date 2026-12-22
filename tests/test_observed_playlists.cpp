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

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QFile>
#include <QJsonDocument>
#include <QTemporaryDir>

#include <sqlite3.h>
#include <sstream>

namespace {
using namespace Qt::StringLiterals;
using Object = QJsonObject;
using Array = QJsonArray;
namespace md = muzaiten::musicdata;

Object track(QString occurrence)
{
    return {{"kind", "track"}, {"title", "A"}, {"artist", "Artist"}, {"release", Object{{"title", "Album"}}},
            {"duration_ms", 105000}, {"occurrence_key", occurrence}, {"playable", "playable"},
            {"source", Object{{"service", "music"}, {"item", "track"}, {"key", "T"}}},
            {"artwork", Object{{"handle", "temporary"}}}, {"delivering_key", "temporary"}};
}

Object detail(Array items, int total, bool more = false, QString account = u"one"_s, int generation = 3)
{
    return {{"kind", "item"}, {"collection_kind", "finite"}, {"ordering", "newest-first"},
            {"account_pin", account},
            {"session", Object{{"extension_id", "extension"}, {"connection_id", "conn-" + account},
                               {"connection_generation", generation}, {"process_generation", 42}}},
            {"item", Object{{"kind", "playlist"}, {"title", "My playlist"},
                             {"source", Object{{"service", "music"}, {"item", "playlist"}, {"key", "P"}}}}},
            {"items", items}, {"total_count", total}, {"has_more", more},
            {"next_cursor", more ? "temporary" : ""}};
}

std::vector<md::Value> records(const Object &output)
{
    auto bytes = QByteArray::fromBase64(output["mzt_base64"].toString().toLatin1());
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
        profile.root = root.filePath(sub);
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
    QFile selected(profile.data + "/generations/selected.cbor");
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
        d::detail::Database writer(path.filePath().toStdString(), true);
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
        item["source"] = Object{{"service", "music"}, {"item", "track"}, {"key", "T"}, {"scope", scope}};
        return item;
    };
    auto a = row("first", "public"), b = row("second", "public"), c = row("third", "account");
    auto unheld = row("hint", "public"), provisional = row("staged", "public");
    unheld["source"] = Object{{"service", "music"}, {"item", "track"}, {"key", "other"}, {"scope", "public"}};
    unheld["recording_id"] = QString::fromStdString(rec);
    provisional["artwork"] = Object{{"provisional", true}, {"ref", "https://example.invalid/secret"}};
    ObservedPlaylists store(profile);
    QString error;
    const auto observed = store.observe(detail({a,b,c,unheld,provisional}, 5), &error);
    const auto id = observed["id"].toString(), revision = observed["revision"].toString();
    const auto out = store.exportMzt(id, revision, &error);
    check(!out.isEmpty(), error);
    const auto doc = records(out);
    const auto coverage = out["coverage"].toObject();
    check(coverage["matched"] == 3 && coverage["unbound"] == 1 && coverage["excluded"] == 1
        && coverage["pdq"] == 3 && coverage["palette"] == 3 && coverage["placeholder"] == 3,
        QString::fromUtf8(QJsonDocument(coverage).toJson()));
    check(nth(doc, "artwork") && !nth(doc, "artwork", 1) && nth(doc, "evidence", 1)
        && !nth(doc, "evidence", 2) && nth(doc, "link") && !nth(doc, "link", 1), "Wrong artwork closure");
    for (int i = 0; i < 5; ++i) {
        const auto *place = nth(doc, "occurrence", i);
        check(place && textMember(*place, "id") == observed["items"].toArray().at(i).toObject()["occurrence_id"].toString().toStdString()
              && textMember(*place, "status") == (i < 3 ? "resolved" : "unresolved")
              && textMember(*place, "bound_to") == (i < 2 ? pub : i == 2 ? priv : ""), "Wrong occurrence linkage");
    }
    const auto file = root.filePath("private.mzt");
    check(ObservedExport::publish(out, file), "Cannot publish private file");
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
    check(!shared.isEmpty(), error);
    const auto portable = records(shared);
    check(nth(portable, "evidence") && !nth(portable, "evidence", 1)
        && textMember(*nth(portable, "evidence"), "id") == publicEvidence && nth(portable, "link")
        && !nth(portable, "binding"), "Share leaked private evidence or dropped catalogue image");
    const auto bytes = QByteArray::fromBase64(shared["mzt_base64"].toString().toLatin1());
    check(!bytes.contains("private-image-key") && !bytes.contains("secret") && !bytes.contains("artwork_receipt")
        && !bytes.contains("conn-one"), "Disallowed source");
    const auto plain = store.exportMzt(id, revision, &error, true);
    check(!plain.isEmpty() && !nth(records(plain), "artwork"), error);
    const auto other = store.observe(detail({c}, 1, false, "another"), &error);
    check(store.exportMzt(other["id"].toString())["coverage"].toObject()["unbound"] == 1, "Cross-account artwork");
    const auto pending = row("pending", "public");
    auto pinned = pending;
    pinned["artwork"] = Object{{"sha256", QString("02").repeated(32)}};
    const auto later = store.observe(detail({pinned}, 1), &error);
    const auto pendingRevision = later["revision"].toString();
    check(store.exportMzt(id, pendingRevision)["coverage"].toObject()["pending"] == 1, "Unpinned replacement");
    const auto art2 = mint("artwork");
    seed(RecordKind::Artwork, idBody(art2));
    image(art2, pub, 2, false);
    link(rec, "depicted-by", art2);
    const auto unsignedFile = store.exportMzt(id, pendingRevision, &error);
    check(unsignedFile["coverage"].toObject()["pending"] == 1 && nth(records(unsignedFile), "artwork"),
        "Unsigned observation");
    const auto unsignedSnapshot = store.observe(detail({pinned}, 1), &error);
    image(art2, pub, 2, true);
    check(store.exportMzt(id, unsignedSnapshot["revision"].toString())["coverage"].toObject()["pdq"] == 1,
        "Unsigned snapshot lost the matching measurement");
    const auto signedFile = store.exportMzt(id, pendingRevision, &error);
    check(signedFile["coverage"].toObject()["placeholder"] == 1, "Pinned late measurement");
    const auto ambiguous = store.observe(detail({pending}, 1), &error);
    check(store.exportMzt(id, ambiguous["revision"].toString())["coverage"].toObject()["ambiguous"] == 1,
        "Ambiguous edition was guessed");
    check(ObservedPlaylists(profile).exportMzt(id, revision, &error) == out, "Historical cover drift");
    const auto copy = store.fork("Recovered copy", store.read(id, revision)["items"].toArray(), &error);
    check(store.exportMzt(copy["id"].toString())["coverage"] == coverage, "Recovery lost evidence");
    auto changed = copy["items"].toArray().at(2).toObject();
    changed["source_account"] = "another";
    const auto wrongOwner = store.fork("Different owner", {changed}, &error);
    check(!nth(records(store.exportMzt(wrongOwner["id"].toString())), "artwork"), "Reused foreign receipt");
    ExtensionPlaylistDetail remote;
    remote.playlistId = "remote";
    remote.title = "Recovery";
    remote.revision = "remote-version";
    remote.complete = true;
    remote.collectionKind = "finite";
    remote.totalCount = 1;
    remote.items.append(ExtensionPlaylistItem{"T", "recovery", {}, {}});
    const auto recovery = store.preserveRemote("extension", "one", 3, "music", remote, &error);
    const auto backup = store.exportMzt(recovery["id"].toString(), recovery["revision"].toString(), &error);
    check(!backup.isEmpty() && backup["coverage"].toObject()["matched"] == 1
        && textMember(*nth(records(backup), "occurrence"), "bound_to") == priv, "Recovery binding");
    check(selected.remove(), "Could not detach fixture generation");
    check(store.exportMzt(id, revision, &error) == out, "Sealed evidence depends on live Core");

    Array many;
    for (int i = 0; i < 5000; ++i) {
        auto item = track(QString::number(i));
        QString title;
        for (int block = 0; block < 8; ++block)
            title += QString::fromLatin1(QCryptographicHash::hash(QByteArray::number(i * 8 + block),
                QCryptographicHash::Sha256).toHex());
        item["title"] = title;
        many.append(item);
    }
    const auto large = store.fork("Large", many, &error);
    const auto largeId = large["id"].toString(), largeRevision = large["revision"].toString();
    check(!largeId.isEmpty() && store.exportMzt(largeId, largeRevision, &error).isEmpty()
          && error.contains(".mzt"), "Oversized inline reply accepted");
    const auto destinationFile = root.filePath("large.mzt");
    const auto written = store.exportMzt(largeId, largeRevision, &error, false, false, destinationFile);
    check(written["written"].toBool() && !written.contains("mzt_base64")
        && QJsonDocument(written).toJson().size() < 1024 && QFileInfo(destinationFile).size() > 768 * 1024
        && readMztForImport(destinationFile.toStdString()).carrier == Carrier::Mzt, error);
}
} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QString error;
#define CHECK(condition) do { if (!(condition)) { qCritical("Line %d: %s (%s)", __LINE__, #condition, qPrintable(error)); return 1; } } while (false)
    QTemporaryDir temp;
    CHECK(temp.isValid());
    AppPaths::Profile profile;
    profile.data = temp.filePath("data");
    auto first = track("first");
    first.insert("added_at_ms", 1711111111234LL);
    auto second = track("second");
    auto missing = track("third");
    missing.insert("playable", "unplayable");
    missing.insert("title", "Unavailable");
    const Array all{first, second, missing};
    QString id, partial;
    {
        ObservedPlaylists store(profile);
        CHECK(store.list(&error).isEmpty() && error.isEmpty());
        CHECK(!QFile::exists(profile.data));
        auto card = detail(all, 3);
        card.insert("kind", "page");
        CHECK(store.observe(card).isEmpty() && !QFile::exists(profile.data));
        const auto seen = store.observe(detail({first}, 3, true), &error);
        CHECK(!seen.isEmpty() && !seen["complete"].toBool());
        id = seen["id"].toString();
        partial = seen["revision"].toString();
        CHECK(!id.isEmpty() && !partial.isEmpty());
    }

    ObservedPlaylists store(profile);
    CHECK(store.lookup("music", "one", "P", &error)["revision"] == partial);
    CHECK(store.lookup("music", "two", "P").isEmpty());
    CHECK(store.lookup("other", "one", "P").isEmpty());
    CHECK(store.lookup("music", "one", "Q").isEmpty());
    CHECK(store.observe(detail({second}, 1, false, "two"))["id"] != id);
    CHECK(store.list().size() == 2 && !store.list().first().toObject().contains("items"));
    const auto saved = store.observe(detail(all, 3), &error);
    const auto complete = saved["revision"].toString();
    CHECK(saved["complete"].toBool() && saved["id"] == id && partial != complete);
    const auto rows = saved["items"].toArray();
    CHECK(rows.size() == 3);
    CHECK(rows.at(0).toObject()["occurrence_id"] != rows.at(1).toObject()["occurrence_id"]);
    CHECK(rows.at(0).toObject()["occurrence_id"] == store.read(id, partial)["items"].toArray().at(0).toObject()["occurrence_id"]);
    CHECK(!rows.at(1).toObject().contains("added_at_ms"));
    CHECK(!QJsonDocument(saved).toJson().contains("temporary") && !saved.contains("session"));
    CHECK(store.observe(detail(all, 3))["revision"] == complete);
    CHECK(store.history(id).size() == 2);
    auto conflict = detail(all, 3);
    conflict.insert("account_pin", "two");
    CHECK(store.observe(conflict).isEmpty());
    conflict.insert("session", Object{{"extension_id", "different"}, {"connection_id", "c"}, {"connection_generation", 1}});
    CHECK(store.observe(conflict).isEmpty());
    const auto exact = store.exportMzt(id, {}, &error);
    CHECK(!exact.isEmpty() && exact["losses"].toArray().contains("artwork-unbound"_L1));
    CHECK(store.commit(id, complete, rows, &error)["revision"] == complete);
    CHECK(store.history(id).size() == 2 && !store.read(id)["local"].toBool());
    CHECK(store.observe(detail({first, first}, 2)).isEmpty());
    CHECK(store.observe(detail(all, 3, false, "one", 2)).isEmpty());
    CHECK(store.observe(detail(all, 3, false, "", 4)).isEmpty());
    CHECK(store.read(id)["revision"] == complete);
    auto reopenedDetail = detail({second}, 3, false, "one", 4);
    const auto partialAgain = store.observe(reopenedDetail);
    CHECK(partialAgain["id"] == id && partialAgain["generation"] == 4 && !partialAgain["complete"].toBool());
    reopenedDetail.remove("total_count");
    CHECK(!store.observe(reopenedDetail)["complete"].toBool());
    CHECK(store.read(id)["revision"] == complete);
    CHECK(store.observe(detail({}, 0)).isEmpty());
    const auto cleared = store.observe(detail({}, 0, false, "one", 4), &error);
    CHECK(cleared["complete"].toBool() && store.read(id)["count"].toInt(-1) == 0);
    CHECK(store.read(id, complete)["items"].toArray() == rows);
    CHECK(store.read(id, "wrong").isEmpty());
    const auto recovered = store.fork("Recovered", rows, &error);
    CHECK(recovered["id"] != id && recovered["independent"].toBool() && recovered["account"].toString().isEmpty());
    CHECK(recovered["items"].toArray().at(0).toObject()["added_at_ms"].toInteger() == 1711111111234LL);
    CHECK(store.fork("  ", rows).isEmpty());
    CHECK(store.commit(id, complete, rows).isEmpty());

    const auto refreshed = store.observe(detail(all, 3, false, "one", 4), &error);
    const auto base = refreshed["items"].toArray();
    CHECK(base.size() == 3);
    const auto edit = store.commit(id, refreshed["revision"].toString(),
                                  {base.at(2), base.at(0), base.at(1)}, &error, "Edited");
    CHECK(edit["local"].toBool() && edit["title"] == "Edited"_L1);
    CHECK(edit["items"].toArray().first() == base.at(2));
    CHECK(store.commit(id, refreshed["revision"].toString(), {}).isEmpty());
    const auto incoming = store.observe(detail({second}, 1, false, "one", 4), &error);
    const auto pinned = ObservedPlaylists(profile).read(id);
    CHECK(pinned["revision"] == edit["revision"] && pinned["latest_observation"] == incoming["revision"]);
    CHECK(store.read(id, incoming["revision"].toString())["items"].toArray().size() == 1);
    auto mix = detail({track(""), track("")}, 2, false, "two");
    mix.insert("detail_dynamic", true);
    const auto observedMix = store.observe(mix, &error);
    CHECK(!observedMix["complete"].toBool() && observedMix["collection_kind"] == "generated"_L1);
    CHECK(observedMix["items"].toArray().size() == 2);
    CHECK(store.observe(mix)["revision"] == observedMix["revision"]);
    CHECK(store.history(observedMix["id"].toString()).size() == 2);

    const auto prefix = store.observe(detail({track(""), track("")}, 3, true, "three"), &error);
    const auto prefixRevision = prefix["revision"].toString();
    const auto page = detail({track(""), track(""), first}, 3, false, "three");
    auto different = page;
    different.insert("session", Object{{"extension_id", "extension"}, {"connection_id", "fresh"}, {"connection_generation", 3}});
    CHECK(store.observe(different, nullptr, prefixRevision).isEmpty());
    CHECK(store.observe(detail({track(""), track(""), first}, 3, false, "three", 4), nullptr, prefixRevision).isEmpty());
    const auto appended = store.observe(page, &error, prefixRevision);
    CHECK(appended["complete"].toBool());
    const auto pages = appended["items"].toArray();
    CHECK(pages.at(0) == prefix["items"].toArray().at(0) && pages.at(1) == prefix["items"].toArray().at(1));
    CHECK(pages.at(0).toObject()["occurrence_id"] != pages.at(1).toObject()["occurrence_id"]);
    CHECK(store.observe(detail({first}, 1, false, "three"), nullptr, prefixRevision).isEmpty());
    CHECK(store.observe(page, nullptr, complete).isEmpty());
    CHECK(store.read(prefix["id"].toString())["revision"] == appended["revision"]);
    CHECK(store.observe(page, &error, prefixRevision)["revision"] == appended["revision"]);
    CHECK(store.observe(page)["items"].toArray().at(0) != pages.at(0));

    ExtensionPlaylistDetail remote;
    remote.playlistId = "P";
    remote.title = "Remote";
    remote.revision = "provider-revision";
    remote.collectionKind = "finite";
    remote.ordering = "manual";
    remote.items.push_back({"T", "first", {}, 1711111111234LL});
    CHECK(store.preserveRemote("extension", "one", 4, "music", remote).isEmpty());
    remote.complete = true;
    remote.nextCursor = "next";
    CHECK(store.preserveRemote("extension", "one", 4, "music", remote).isEmpty());
    remote.nextCursor.clear();
    const auto recovery = store.preserveRemote("extension", "one", 4, "music", remote, &error);
    CHECK(recovery["recovery"].toBool() && recovery["id"] == id && recovery["ordering"] == "manual"_L1);
    CHECK(store.read(id, recovery["revision"].toString())["provider_revision"] == remote.revision);
    CHECK(store.read(id)["revision"] == edit["revision"]);

    const auto output = store.exportMzt(id, complete, &error);
    CHECK(output == exact);
    const auto parsed = records(output);
    const auto *header = nth(parsed, "header");
    CHECK(header && md::textMember(*header, "ordering") == "newest-first" && md::textMember(*header, "history") == "full");
    CHECK(md::textMember(*header, "revision") == complete.toStdString());
    const auto &sources = md::items(md::member(header, "sources"));
    CHECK(sources.size() == 2 && md::textMember(sources[0], "key") == "P" && md::textMember(sources[0], "account") == "one");
    CHECK(!md::member(nth(parsed, "version"), "after_revision"));
    CHECK(integer(nth(parsed, "version", 1), "after_revision") == 0 && !nth(parsed, "version", 2));
    CHECK(md::text(md::member(nth(parsed, "revision"), "cause")) == "first-source-version");
    CHECK(md::text(md::member(nth(parsed, "revision", 1), "cause")) == "apply");
    const auto &changes = md::items(md::member(nth(parsed, "proposal"), "changes"));
    CHECK(changes.size() == 2 && md::textMember(changes[0], "kind") == "addition" && integer(&changes[1], "applied") == 1);
    CHECK(md::items(md::member(nth(parsed, "baseline"), "order")).size() == 3);
    CHECK(md::text(md::member(nth(parsed, "binding"), "baseline_revision")) == complete.toStdString());
    CHECK(md::text(md::member(nth(parsed, "binding"), "account")) == "one");
    const auto *place = md::member(parsed[1], "occurrence");
    CHECK(place && md::textMember(*place, "id") == rows.at(0).toObject()["occurrence_id"].toString().toStdString());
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
    const auto empty = records(store.exportMzt(id, cleared["revision"].toString()));
    CHECK(nth(empty, "former", 2) && !nth(empty, "occurrence") && !nth(empty, "revision", 3));
    CHECK(integer(nth(empty, "version", 4), "after_revision") == 1);
    const auto &episodes = md::items(md::member(nth(empty, "trace"), "episodes"));
    CHECK(episodes.size() == 1 && integer(&episodes[0], "closed") == 2);
    const auto edited = store.exportMzt(id, {}, &error);
    CHECK(!edited.isEmpty() && edited == ObservedPlaylists(profile).exportMzt(id));
    const auto bytes = QByteArray::fromBase64(edited["mzt_base64"].toString().toLatin1());
    CHECK(!bytes.contains("provider-revision") && !bytes.contains("temporary") && !bytes.contains("source_generation"));
    const auto local = records(edited);
    CHECK(md::text(md::member(nth(local, "revision", 4), "cause")) == "reorder");
    CHECK(integer(nth(local, "version", 7), "after_revision") == 4 && !nth(local, "revision", 5));
    CHECK(md::text(md::member(nth(local, "binding"), "baseline_revision")) == refreshed["revision"].toString().toStdString());
    CHECK(md::text(md::member(nth(local, "occurrence"), "id")) == base[2].toObject()["occurrence_id"].toString().toStdString());
    const auto backup = store.exportMzt(id, recovery["revision"].toString());
    CHECK(backup["losses"].toArray().contains("history-omitted"_L1) && !nth(records(backup), "revision"));
    const auto copy = records(store.exportMzt(recovered["id"].toString()));
    CHECK(md::text(md::member(nth(copy, "header"), "history")) == "orders");
    CHECK(md::text(md::member(nth(copy, "revision"), "cause")) == "snapshot" && !nth(copy, "binding"));
    auto unknown = detail({first}, 1, false, "four");
    unknown.insert("ordering", "unexpected");
    unknown.remove("collection_kind");
    const auto segment = store.observe(unknown, &error);
    CHECK(!segment["complete"].toBool());
    const auto exported = store.exportMzt(segment["id"].toString(), {}, &error);
    CHECK(exported["losses"].toArray().contains("ordering-omitted"_L1));
    CHECK(!md::member(md::member(records(exported)[0], "header"), "ordering"));

    // A cumulative second page repeats the first 150 rows, including dates.
    // Only the new rows can supply fresh evidence at this boundary.
    Array large;
    for (int i = 0; i < 150; ++i) large.append(i == 0 ? first : track(QString::number(i)));
    const auto pageStart = store.observe(detail(large, 152, true, "paged"), &error);
    const auto paged = pageStart["id"].toString();
    CHECK(pageStart["account"] == "paged" && pageStart["connection_id"] == "conn-paged");
    large.append(missing);
    large.append(second);
    const auto tail = detail(large, 152, false, "paged");
    const auto end = store.observe(tail, &error, pageStart["revision"].toString());
    const auto pageId = end["revision"].toString();
    CHECK(!pageId.isEmpty() && end["complete"].toBool());
    const auto replay = store.exportMzt(paged, pageId, &error);
    CHECK(!replay.isEmpty() && replay["coverage"].toObject()["unbound"] == 152);
    CHECK(store.observe(tail, &error, pageStart["revision"].toString()) == end);
    CHECK(store.history(paged).size() == 2 && replay == ObservedPlaylists(profile).exportMzt(paged, pageId));
    const auto pagedDoc = records(replay);
    CHECK(nth(pagedDoc, "occurrence", 151) && !nth(pagedDoc, "occurrence", 152));
    const auto &segments = md::items(md::member(nth(pagedDoc, "revision", 1), "order"));
    CHECK(segments.size() == 3 && md::items(&segments[0]).size() == 2);
    CHECK(std::get<std::uint64_t>(md::items(&segments[0])[1].data) == 150);
    CHECK(md::items(md::member(nth(pagedDoc, "trace"), "added_at")).size() == 1);

    auto undated = first;
    undated.remove("added_at_ms");
    const auto shortPage = store.observe(detail({undated}, 152, true, "paged"), &error);
    CHECK(shortPage["items"].toArray()[0].toObject()["added_at_ms"] == first["added_at_ms"]);
    CHECK(!store.observe(tail, &error, shortPage["revision"].toString()).isEmpty());
    CHECK(store.read(paged)["revision"] == pageId);
    const auto confirmed = records(store.exportMzt(paged));
    CHECK(nth(confirmed, "version", 3) && !nth(confirmed, "revision", 2));
    CHECK(md::items(md::member(nth(confirmed, "trace"), "added_at")).size() == 1);
    auto changedOrder = detail({first, second}, 2, false, "edits");
    const auto initial = store.observe(changedOrder);
    const auto editable = initial["id"].toString();
    changedOrder.insert("ordering", "manual");
    const auto manual = store.observe(changedOrder, &error);
    const auto removed = store.commit(editable, manual["revision"].toString(), {manual["items"].toArray()[1]}, &error);
    CHECK(!removed.isEmpty());
    const auto reduced = records(store.exportMzt(editable, {}, &error));
    CHECK(md::text(md::member(nth(reduced, "revision", 1), "cause")) == "ordering");
    CHECK(md::text(md::member(nth(reduced, "revision", 1), "previous")) == "newest-first");
    CHECK(md::text(md::member(nth(reduced, "revision", 2), "cause")) == "remove");
    CHECK(integer(nth(reduced, "revision", 2), "occurrence") == 1 && nth(reduced, "former"));
    const auto afterRemoval = store.observe(changedOrder, &error);
    CHECK(!afterRemoval.isEmpty() && afterRemoval["revision"] != manual["revision"]);
    CHECK(store.observe(changedOrder, &error)["revision"] == afterRemoval["revision"]);
    changedOrder.insert("items", Array{second, first});
    CHECK(!store.observe(changedOrder, &error).isEmpty());
    const auto rebound = records(store.exportMzt(editable, {}, &error));
    const auto &reopened = md::items(md::member(nth(rebound, "trace", 1), "episodes"));
    CHECK(reopened.size() == 2 && integer(&reopened[0], "closed") == 2 && integer(&reopened[1], "version") == 2);
    CHECK(integer(nth(rebound, "version", 2), "after_revision") == 2 && integer(nth(rebound, "version", 3), "after_revision") == 2);
    CHECK(!nth(rebound, "proposal") && !nth(rebound, "revision", 3));
    CHECK(!store.commit(editable, removed["revision"].toString(), {removed["items"].toArray()[0], track("new")}).isEmpty());
    const auto unsupported = store.exportMzt(editable, {}, &error);
    CHECK(unsupported["losses"].toArray().contains("history-omitted"_L1));
    const auto snapshot = records(unsupported);
    CHECK(nth(snapshot, "occurrence", 1) && !nth(snapshot, "revision") && !nth(snapshot, "binding"));

    const auto ordered = store.observe(detail(all, 3, false, "rotation"));
    const auto rotated = store.observe(detail({missing, first, second}, 3, false, "rotation"));
    CHECK(ordered["id"] == rotated["id"] && ordered["revision"] != rotated["revision"]);
    const auto rotation = records(store.exportMzt(rotated["id"].toString()));
    const auto &moves = md::items(md::member(nth(rotation, "proposal"), "changes"));
    CHECK(moves.size() == 1 && md::textMember(moves[0], "kind") == "move" && integer(&moves[0], "occurrence") == 0);

    // A schema 1 payload is a compressed array with no saved-head boundary.
    // A subsequent write must not manufacture a boundary for the older row.
    AppPaths::Profile old;
    old.data = temp.filePath("legacy");
    ObservedPlaylists legacy(old);
    const auto original = legacy.observe(detail({first}, 1));
    const auto oldId = original["id"].toString();
    const auto array = qCompress(QJsonDocument(original["items"].toArray()).toJson(QJsonDocument::Compact), 1);
    sqlite3 *db = nullptr;
    CHECK(sqlite3_open_v2(QFile::encodeName(old.data + "/observed-playlists.sqlite"_L1).constData(),
                          &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
    const auto downgrade = "PRAGMA user_version=1; UPDATE versions SET items=x'" + array.toHex() + "'";
    CHECK(sqlite3_exec(db, downgrade.constData(), nullptr, nullptr, nullptr) == SQLITE_OK);
    CHECK(sqlite3_close(db) == SQLITE_OK);
    CHECK(legacy.read(oldId) == original);
    CHECK(legacy.exportMzt(oldId)["losses"].toArray().contains("history-omitted"_L1));
    CHECK(!legacy.observe(detail(all, 3), &error).isEmpty());
    CHECK(legacy.read(oldId, original["revision"].toString())["items"] == original["items"]);
    CHECK(legacy.exportMzt(oldId)["losses"].toArray().contains("history-omitted"_L1));
    const auto start = store.observe(detail(all, 3, false, "follow"), &error);
    const auto followId = start["id"].toString();
    const auto localHead = store.commit(followId, start["revision"].toString(),
                                        start["items"].toArray(), &error, "Pinned");
    const auto pinnedId = localHead["revision"].toString();
    const auto shortRead = store.observe(detail({first}, 3, true, "follow"), &error);
    CHECK(store.follow(followId, pinnedId, shortRead["revision"].toString(), &error).isEmpty());
    const auto observed = store.observe(detail({second}, 1, false, "follow"), &error);
    const auto fullId = observed["revision"].toString();
    CHECK(store.follow(followId, pinnedId, start["revision"].toString(), &error).isEmpty());
    CHECK(store.follow(followId, fullId, fullId, &error).isEmpty());
    const auto followed = store.follow(followId, pinnedId, fullId, &error);
    CHECK(followed["items"] == observed["items"] && !followed["local"].toBool());
    CHECK(store.read(followId, pinnedId)["title"] == "Pinned"_L1);
    CHECK(!store.observe(detail(all, 3, false, "follow"), &error).isEmpty());
    CHECK(store.read(followId)["count"].toInt() == 3);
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
