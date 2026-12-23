#include "scrobble/ListenBrainzUrl.h"
#include "scrobble/ScrobbleDestination.h"

#include <QHash>
#include <QTest>

using namespace ScrobbleDestinationConfig;

namespace {

// JSON fixtures read far better without escaped quotes on every key, and moc's
// preprocessor does not cope with raw string literals, so single quotes stand in
// for double quotes here and are swapped back before parsing.
std::string json(const QString &singleQuoted)
{
    return QString(singleQuoted).replace(QLatin1Char('\''), QLatin1Char('"')).toStdString();
}

}   // namespace

class ScrobbleDestinationsTest final : public QObject {
    Q_OBJECT

private slots:
    void defaultsHoldTheReservedDestinations();
    void roundTripsCustomDestinations();
    void roundTripsAwkwardNames();
    void roundTripsPathPrefixedUrls();
    void mintedIdsAreUuidStyleAndNeverReused();
    void restoresMissingReservedDestinations();
    void correctsTamperedReservedFields();
    void dropsUnusableCustomEntries();
    void malformedCustomIdsCannotAddressTokenSettings();
    void storedAddressesAreNormalizedOnLoad();
    void storedAddressesThatCannotNormalizeAreDiscarded();
    void orphanTokenKeysExcludeLoadedDestinations();
    void lastFmHasNoTokenKeyOfItsOwn();
    void disablingReservedDestinationUpdatesCentralDocument();
    void degradesToDefaultsOnGarbage_data();
    void degradesToDefaultsOnGarbage();
    void tokenKeysArePerDestination();
};

void ScrobbleDestinationsTest::defaultsHoldTheReservedDestinations()
{
    const ScrobbleDestinationSet set = defaults();
    QCOMPARE(set.items.size(), std::size_t{2});
    QCOMPARE(set.items.at(0).id, lastFmId());
    QCOMPARE(set.items.at(0).type, ScrobbleDestination::Type::LastFm);
    QCOMPARE(set.items.at(1).id, listenBrainzId());
    QCOMPARE(set.items.at(1).apiRoot, ListenBrainzUrl::officialApiRoot());

    for (const ScrobbleDestination &item : set.items) {
        QVERIFY(item.isReserved());
        QVERIFY(!item.enabled);
    }
}

void ScrobbleDestinationsTest::roundTripsCustomDestinations()
{
    ScrobbleDestinationSet set = defaults();
    const std::string id = set.addCustom("Koito", "https://koito.example/1", true);

    const std::string document = toJson(set);
    QVERIFY(document.find("nextCustomSequence") == std::string::npos);
    const ScrobbleDestinationSet reloaded = fromJson(document);
    QCOMPARE(reloaded.items.size(), std::size_t{3});

    const ScrobbleDestination *koito = reloaded.find(id);
    QVERIFY(koito != nullptr);
    QCOMPARE(koito->name, std::string("Koito"));
    QCOMPARE(koito->apiRoot, std::string("https://koito.example/1"));
    QCOMPARE(koito->type, ScrobbleDestination::Type::ListenBrainzCompatible);
    QVERIFY(koito->enabled);
    QVERIFY(!koito->isReserved());
}

void ScrobbleDestinationsTest::roundTripsAwkwardNames()
{
    // Names are free text and land in a JSON document; quoting, backslashes,
    // newlines and non-Latin scripts must survive the trip verbatim.
    const std::vector<std::string> names = {
        "He said \"scrobble\"",
        "back\\slash",
        "two\nlines",
        "音楽 サーバー",
        "emoji \U0001F3B5",
        "   padded   ",
    };

    ScrobbleDestinationSet set = defaults();
    std::vector<std::string> ids;
    for (const std::string &name : names) {
        ids.push_back(set.addCustom(name, "https://example.test/1", false));
    }

    const ScrobbleDestinationSet reloaded = fromJson(toJson(set));
    for (std::size_t index = 0; index < names.size(); ++index) {
        const ScrobbleDestination *item = reloaded.find(ids.at(index));
        QVERIFY(item != nullptr);
        QCOMPARE(item->name, names.at(index));
    }
}

void ScrobbleDestinationsTest::roundTripsPathPrefixedUrls()
{
    ScrobbleDestinationSet set = defaults();
    const std::string prefixed = ListenBrainzUrl::normalizeBase("https://example.test/music").apiRoot;
    const std::string ported = ListenBrainzUrl::normalizeBase("http://127.0.0.1:4110/koito").apiRoot;
    const std::string a = set.addCustom("Prefixed", prefixed, true);
    const std::string b = set.addCustom("Ported", ported, true);

    const ScrobbleDestinationSet reloaded = fromJson(toJson(set));
    QCOMPARE(reloaded.find(a)->apiRoot, std::string("https://example.test/music/1"));
    QCOMPARE(reloaded.find(b)->apiRoot, std::string("http://127.0.0.1:4110/koito/1"));
}

void ScrobbleDestinationsTest::mintedIdsAreUuidStyleAndNeverReused()
{
    ScrobbleDestinationSet set = defaults();
    const std::string first = set.addCustom("A", "https://a.test/1", true);
    const std::string second = set.addCustom("B", "https://b.test/1", true);
    QVERIFY(first != second);
    QVERIFY(isCustomId(first));
    QVERIFY(isCustomId(second));

    // Removing a destination must not hand its id to the next one: delivery rows
    // and tokens are keyed by id, so reuse would resurrect a dead backlog.
    std::erase_if(set.items, [&](const ScrobbleDestination &item) { return item.id == second; });
    ScrobbleDestinationSet reloaded = fromJson(toJson(set));
    const std::string third = reloaded.addCustom("C", "https://c.test/1", true);
    QVERIFY(third != first);
    QVERIFY(third != second);

    // And the guarantee survives removing every custom entry.
    std::erase_if(reloaded.items, [](const ScrobbleDestination &item) { return !item.isReserved(); });
    const std::string fourth = fromJson(toJson(reloaded))
                                   .addCustom("D", "https://d.test/1", true);
    QVERIFY(fourth != first);
    QVERIFY(fourth != second);
    QVERIFY(fourth != third);
    QVERIFY(isCustomId(fourth));
}

void ScrobbleDestinationsTest::restoresMissingReservedDestinations()
{
    const std::string document = json(QStringLiteral(
        "{'version':1,'destinations':["
        "{'id':'4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c','type':'listenbrainz','name':'Koito',"
        "'apiRoot':'https://koito.example/1','enabled':true}]}"));

    const ScrobbleDestinationSet set = fromJson(document);
    QCOMPARE(set.items.size(), std::size_t{3});
    QVERIFY(set.find(lastFmId()) != nullptr);
    QVERIFY(set.find(listenBrainzId()) != nullptr);
    QVERIFY(set.find("4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c") != nullptr);
    QCOMPARE(set.find(listenBrainzId())->apiRoot, ListenBrainzUrl::officialApiRoot());
}

void ScrobbleDestinationsTest::correctsTamperedReservedFields()
{
    // The reserved destinations' type and URL are ours to define. A document
    // claiming otherwise must not be able to redirect official ListenBrainz
    // traffic or turn Last.fm into a compatible endpoint.
    const std::string document = json(QStringLiteral(
        "{'version':1,'destinations':["
        "{'id':'listenbrainz','type':'listenbrainz','name':'LB',"
        "'apiRoot':'https://evil.test/1','enabled':true},"
        "{'id':'lastfm','type':'listenbrainz','name':'Last.fm',"
        "'apiRoot':'https://evil.test/1','enabled':true}]}"));

    const ScrobbleDestinationSet set = fromJson(document);
    QCOMPARE(set.find(listenBrainzId())->apiRoot, ListenBrainzUrl::officialApiRoot());
    QCOMPARE(set.find(lastFmId())->type, ScrobbleDestination::Type::LastFm);
    QVERIFY(set.find(lastFmId())->apiRoot.empty());
    // Enabled state, unlike identity, is genuinely the user's.
    QVERIFY(set.find(listenBrainzId())->enabled);
}

void ScrobbleDestinationsTest::dropsUnusableCustomEntries()
{
    const std::string document = json(QStringLiteral(
        "{'version':1,'destinations':["
        "{'id':'','type':'listenbrainz','name':'No id','apiRoot':'https://a.test/1'},"
        "{'id':'custom-1','type':'listenbrainz','name':'No url','apiRoot':''},"
        "{'id':'5e97b3c7-5a40-4d1f-bfdc-d9a5cf8e205f','type':'listenbrainz','name':'Fine','apiRoot':'https://b.test/1'},"
        "{'id':'5e97b3c7-5a40-4d1f-bfdc-d9a5cf8e205f','type':'listenbrainz','name':'Duplicate','apiRoot':'https://c.test/1'}]}"));

    const ScrobbleDestinationSet set = fromJson(document);
    QCOMPARE(set.items.size(), std::size_t{3});   // two reserved plus the one usable custom
    QVERIFY(set.find("custom-1") == nullptr);
    QCOMPARE(set.find("5e97b3c7-5a40-4d1f-bfdc-d9a5cf8e205f")->name, std::string("Fine"));
}

void ScrobbleDestinationsTest::malformedCustomIdsCannotAddressTokenSettings()
{
    const std::string document = json(QStringLiteral(
        "{'version':1,'destinations':["
        "{'id':'custom-9','type':'listenbrainz','name':'Koito','apiRoot':'https://koito.example/1'},"
        "{'id':'A4E26AE7-C361-4797-B457-46A31436934E','type':'listenbrainz','name':'Uppercase','apiRoot':'https://upper.example/1'}]}"));

    const ScrobbleDestinationSet set = fromJson(document);
    QCOMPARE(set.items.size(), std::size_t{2});
    QVERIFY(set.find("custom-9") == nullptr);
    QVERIFY(set.find("A4E26AE7-C361-4797-B457-46A31436934E") == nullptr);
    QVERIFY(tokenSettingKey("custom-9").empty());
    QVERIFY(tokenSettingKey("A4E26AE7-C361-4797-B457-46A31436934E").empty());
}

void ScrobbleDestinationsTest::storedAddressesAreNormalizedOnLoad()
{
    // Written by an older build or by hand: valid, but not in the canonical
    // form every other path stores.
    const std::string document = json(QStringLiteral(
        "{'version':1,'destinations':["
        "{'id':'6f1c2d81-9a4e-4b77-a0d3-1f2e3c4b5a69','type':'listenbrainz','name':'Bare',"
        "'apiRoot':'https://koito.example'},"
        "{'id':'8c2b7f10-3d55-4e91-9a6c-7b8d9e0f1a23','type':'listenbrainz','name':'Slashed',"
        "'apiRoot':'https://other.example/music/'}]}"));

    const ScrobbleDestinationSet set = fromJson(document);
    QCOMPARE(set.find("6f1c2d81-9a4e-4b77-a0d3-1f2e3c4b5a69")->apiRoot,
             std::string("https://koito.example/1"));
    QCOMPARE(set.find("8c2b7f10-3d55-4e91-9a6c-7b8d9e0f1a23")->apiRoot,
             std::string("https://other.example/music/1"));
}

void ScrobbleDestinationsTest::storedAddressesThatCannotNormalizeAreDiscarded()
{
    // Each of these is refused by the Add flow. Loading one would send a token
    // somewhere the user was never allowed to type.
    const std::string document = json(QStringLiteral(
        "{'version':1,'destinations':["
        "{'id':'11111111-1111-4111-8111-111111111111','type':'listenbrainz','name':'Scheme',"
        "'apiRoot':'ftp://koito.example/1'},"
        "{'id':'22222222-2222-4222-8222-222222222222','type':'listenbrainz','name':'Credentials',"
        "'apiRoot':'https://user:secret@koito.example/1'},"
        "{'id':'33333333-3333-4333-8333-333333333333','type':'listenbrainz','name':'Query',"
        "'apiRoot':'https://koito.example/1?to=elsewhere'},"
        "{'id':'44444444-4444-4444-8444-444444444444','type':'listenbrainz','name':'Fine',"
        "'apiRoot':'https://koito.example/1'}]}"));

    const ScrobbleDestinationSet set = fromJson(document);
    QVERIFY(set.find("11111111-1111-4111-8111-111111111111") == nullptr);
    QVERIFY(set.find("22222222-2222-4222-8222-222222222222") == nullptr);
    QVERIFY(set.find("33333333-3333-4333-8333-333333333333") == nullptr);
    QCOMPARE(set.items.size(), std::size_t{3});   // two reserved plus the one usable custom
}

void ScrobbleDestinationsTest::orphanTokenKeysExcludeLoadedDestinations()
{
    const std::string validId = "55555555-5555-4555-8555-555555555555";
    const std::string discardedId = "66666666-6666-4666-8666-666666666666";
    const std::string document = json(QStringLiteral(
        "{'version':1,'destinations':["
        "{'id':'55555555-5555-4555-8555-555555555555','type':'listenbrainz','name':'Valid',"
        "'apiRoot':'https://valid.example/1'},"
        "{'id':'66666666-6666-4666-8666-666666666666','type':'listenbrainz','name':'Discarded',"
        "'apiRoot':'ftp://discarded.example/1'}]}"));

    const ScrobbleDestinationSet loaded = fromJson(document);
    QVERIFY(loaded.find(validId) != nullptr);
    QVERIFY(loaded.find(discardedId) == nullptr);

    const std::string validKey = tokenSettingKey(validId);
    const std::string discardedKey = tokenSettingKey(discardedId);
    const std::string tokenShapedUnrelated = customTokenSettingPrefix() + validId + ".backup.token";
    const std::string reservedShaped = customTokenSettingPrefix() + lastFmId() + ".token";
    QCOMPARE(orphanTokenKeys({validKey, discardedKey, tokenShapedUnrelated, reservedShaped,
                              "listenbrainz.token"}, loaded),
             std::vector<std::string>{discardedKey});
}

void ScrobbleDestinationsTest::lastFmHasNoTokenKeyOfItsOwn()
{
    // Last.fm stores a session key, not a token, so it has no token row. A
    // caller that wrote under this key would put a credential where nothing
    // reads it and nothing clears it.
    QVERIFY(tokenSettingKey(lastFmId()).empty());
}

void ScrobbleDestinationsTest::disablingReservedDestinationUpdatesCentralDocument()
{
    ScrobbleDestinationSet set = defaults();
    QVERIFY(set.setEnabled(lastFmId(), true));

    std::unordered_map<std::string, std::string> settings;
    save([&settings](const std::string &key, const std::string &value) { settings[key] = value; }, set);

    QCOMPARE(settings["lastfm.enabled"], std::string("true"));
    ScrobbleDestinationSet reloaded =
        load([&settings](const std::string &key) { auto it = settings.find(key); return it == settings.end() ? std::string{} : it->second; });
    QVERIFY(reloaded.find(lastFmId())->enabled);

    QVERIFY(reloaded.setEnabled(lastFmId(), false));
    save([&settings](const std::string &key, const std::string &value) { settings[key] = value; }, reloaded);

    QCOMPARE(settings["lastfm.enabled"], std::string("false"));
    reloaded = load([&settings](const std::string &key) { auto it = settings.find(key); return it == settings.end() ? std::string{} : it->second; });
    QVERIFY(!reloaded.find(lastFmId())->enabled);
}

void ScrobbleDestinationsTest::degradesToDefaultsOnGarbage_data()
{
    QTest::addColumn<QString>("document");

    QTest::newRow("empty") << QString();
    QTest::newRow("not json") << QStringLiteral("this is not json");
    QTest::newRow("json array") << QStringLiteral("[1,2,3]");
    QTest::newRow("no destinations key") << QString::fromStdString(json(QStringLiteral("{'version':1}")));
    QTest::newRow("empty destinations") << QString::fromStdString(json(QStringLiteral("{'version':1,'destinations':[]}")));
}

void ScrobbleDestinationsTest::degradesToDefaultsOnGarbage()
{
    QFETCH(QString, document);

    const ScrobbleDestinationSet set = fromJson(document.toStdString());
    QCOMPARE(set.items.size(), std::size_t{2});
    QVERIFY(set.find(lastFmId()) != nullptr);
    QVERIFY(set.find(listenBrainzId()) != nullptr);
}

void ScrobbleDestinationsTest::tokenKeysArePerDestination()
{
    // Official ListenBrainz keeps its long-standing key, so upgrading does not
    // silently lose a configured token.
    QCOMPARE(tokenSettingKey(listenBrainzId()), std::string("listenbrainz.token"));
    const std::string first = "7ba96314-64ba-4bf7-8fb4-e3b2a1c21f9a";
    const std::string second = "2e16ad27-e5d4-4c76-b143-53e9cb1b678a";
    QCOMPARE(tokenSettingKey(first), "scrobble.destination." + first + ".token");
    QVERIFY(tokenSettingKey(first) != tokenSettingKey(second));
}

QTEST_MAIN(ScrobbleDestinationsTest)
#include "test_scrobble_destinations.moc"
