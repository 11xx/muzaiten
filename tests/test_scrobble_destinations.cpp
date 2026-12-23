#include "NativeTest.h"
#include "scrobble/ListenBrainzUrl.h"
#include "scrobble/ScrobbleDestination.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

using namespace ScrobbleDestinationConfig;

namespace {

std::string json(std::string_view singleQuoted)
{
    std::string out(singleQuoted);
    std::replace(out.begin(), out.end(), '\'', '"');
    return out;
}

} // namespace

class ScrobbleDestinationsTest final {
public:
    NT_SUITE(ScrobbleDestinationsTest)
        NT_CASE(defaultsHoldTheReservedDestinations)
        NT_CASE(roundTripsCustomDestinations)
        NT_CASE(roundTripsAwkwardNames)
        NT_CASE(roundTripsPathPrefixedUrls)
        NT_CASE(mintedIdsAreUuidStyleAndNeverReused)
        NT_CASE(restoresMissingReservedDestinations)
        NT_CASE(correctsTamperedReservedFields)
        NT_CASE(dropsUnusableCustomEntries)
        NT_CASE(malformedCustomIdsCannotAddressTokenSettings)
        NT_CASE(storedAddressesAreNormalizedOnLoad)
        NT_CASE(storedAddressesThatCannotNormalizeAreDiscarded)
        NT_CASE(orphanTokenKeysExcludeLoadedDestinations)
        NT_CASE(lastFmHasNoTokenKeyOfItsOwn)
        NT_CASE(disablingReservedDestinationUpdatesCentralDocument)
        NT_DATA_CASE(degradesToDefaultsOnGarbage)
        NT_CASE(tokenKeysArePerDestination)
    NT_END_SUITE()

    void defaultsHoldTheReservedDestinations()
    {
        const ScrobbleDestinationSet set = defaults();
        NT_COMPARE(set.items.size(), std::size_t{2});
        NT_COMPARE(set.items.at(0).id, lastFmId());
        NT_COMPARE(set.items.at(0).type, ScrobbleDestination::Type::LastFm);
        NT_COMPARE(set.items.at(1).id, listenBrainzId());
        NT_COMPARE(set.items.at(1).apiRoot, ListenBrainzUrl::officialApiRoot());

        for (const ScrobbleDestination &item : set.items) {
            NT_VERIFY(item.isReserved());
            NT_VERIFY(!item.enabled);
        }
    }

    void roundTripsCustomDestinations()
    {
        ScrobbleDestinationSet set = defaults();
        const std::string id = set.addCustom("Koito", "https://koito.example/1", true);

        const std::string document = toJson(set);
        NT_VERIFY(document.find("nextCustomSequence") == std::string::npos);
        const ScrobbleDestinationSet reloaded = fromJson(document);
        NT_COMPARE(reloaded.items.size(), std::size_t{3});

        const ScrobbleDestination *koito = reloaded.find(id);
        NT_VERIFY(koito != nullptr);
        NT_COMPARE(koito->name, std::string("Koito"));
        NT_COMPARE(koito->apiRoot, std::string("https://koito.example/1"));
        NT_COMPARE(koito->type, ScrobbleDestination::Type::ListenBrainzCompatible);
        NT_VERIFY(koito->enabled);
        NT_VERIFY(!koito->isReserved());
    }

    void roundTripsAwkwardNames()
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
            NT_VERIFY(item != nullptr);
            NT_COMPARE(item->name, names.at(index));
        }
    }

    void roundTripsPathPrefixedUrls()
    {
        ScrobbleDestinationSet set = defaults();
        const std::string prefixed = ListenBrainzUrl::normalizeBase("https://example.test/music").apiRoot;
        const std::string ported = ListenBrainzUrl::normalizeBase("http://127.0.0.1:4110/koito").apiRoot;
        const std::string a = set.addCustom("Prefixed", prefixed, true);
        const std::string b = set.addCustom("Ported", ported, true);

        const ScrobbleDestinationSet reloaded = fromJson(toJson(set));
        NT_COMPARE(reloaded.find(a)->apiRoot, std::string("https://example.test/music/1"));
        NT_COMPARE(reloaded.find(b)->apiRoot, std::string("http://127.0.0.1:4110/koito/1"));
    }

    void mintedIdsAreUuidStyleAndNeverReused()
    {
        ScrobbleDestinationSet set = defaults();
        const std::string first = set.addCustom("A", "https://a.test/1", true);
        const std::string second = set.addCustom("B", "https://b.test/1", true);
        NT_VERIFY(first != second);
        NT_VERIFY(isCustomId(first));
        NT_VERIFY(isCustomId(second));

        // Removing a destination must not hand its id to the next one: delivery rows
        // and tokens are keyed by id, so reuse would resurrect a dead backlog.
        std::erase_if(set.items, [&](const ScrobbleDestination &item) { return item.id == second; });
        ScrobbleDestinationSet reloaded = fromJson(toJson(set));
        const std::string third = reloaded.addCustom("C", "https://c.test/1", true);
        NT_VERIFY(third != first);
        NT_VERIFY(third != second);

        // And the guarantee survives removing every custom entry.
        std::erase_if(reloaded.items, [](const ScrobbleDestination &item) { return !item.isReserved(); });
        const std::string fourth = fromJson(toJson(reloaded))
                                       .addCustom("D", "https://d.test/1", true);
        NT_VERIFY(fourth != first);
        NT_VERIFY(fourth != second);
        NT_VERIFY(fourth != third);
        NT_VERIFY(isCustomId(fourth));
    }

    void restoresMissingReservedDestinations()
    {
        const std::string document = json(
            "{'version':1,'destinations':["
            "{'id':'4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c','type':'listenbrainz','name':'Koito',"
            "'apiRoot':'https://koito.example/1','enabled':true}]}");

        const ScrobbleDestinationSet set = fromJson(document);
        NT_COMPARE(set.items.size(), std::size_t{3});
        NT_VERIFY(set.find(lastFmId()) != nullptr);
        NT_VERIFY(set.find(listenBrainzId()) != nullptr);
        NT_VERIFY(set.find("4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c") != nullptr);
        NT_COMPARE(set.find(listenBrainzId())->apiRoot, ListenBrainzUrl::officialApiRoot());
    }

    void correctsTamperedReservedFields()
    {
        // The reserved destinations' type and URL are ours to define. A document
        // claiming otherwise must not be able to redirect official ListenBrainz
        // traffic or turn Last.fm into a compatible endpoint.
        const std::string document = json(
            "{'version':1,'destinations':["
            "{'id':'listenbrainz','type':'listenbrainz','name':'LB',"
            "'apiRoot':'https://evil.test/1','enabled':true},"
            "{'id':'lastfm','type':'listenbrainz','name':'Last.fm',"
            "'apiRoot':'https://evil.test/1','enabled':true}]}");

        const ScrobbleDestinationSet set = fromJson(document);
        NT_COMPARE(set.find(listenBrainzId())->apiRoot, ListenBrainzUrl::officialApiRoot());
        NT_COMPARE(set.find(lastFmId())->type, ScrobbleDestination::Type::LastFm);
        NT_VERIFY(set.find(lastFmId())->apiRoot.empty());
        // Enabled state, unlike identity, is genuinely the user's.
        NT_VERIFY(set.find(listenBrainzId())->enabled);
    }

    void dropsUnusableCustomEntries()
    {
        const std::string document = json(
            "{'version':1,'destinations':["
            "{'id':'','type':'listenbrainz','name':'No id','apiRoot':'https://a.test/1'},"
            "{'id':'custom-1','type':'listenbrainz','name':'No url','apiRoot':''},"
            "{'id':'5e97b3c7-5a40-4d1f-bfdc-d9a5cf8e205f','type':'listenbrainz','name':'Fine','apiRoot':'https://b.test/1'},"
            "{'id':'5e97b3c7-5a40-4d1f-bfdc-d9a5cf8e205f','type':'listenbrainz','name':'Duplicate','apiRoot':'https://c.test/1'}]}");

        const ScrobbleDestinationSet set = fromJson(document);
        NT_COMPARE(set.items.size(), std::size_t{3});
        NT_VERIFY(set.find("custom-1") == nullptr);
        NT_COMPARE(set.find("5e97b3c7-5a40-4d1f-bfdc-d9a5cf8e205f")->name, std::string("Fine"));
    }

    void malformedCustomIdsCannotAddressTokenSettings()
    {
        const std::string document = json(
            "{'version':1,'destinations':["
            "{'id':'custom-9','type':'listenbrainz','name':'Koito','apiRoot':'https://koito.example/1'},"
            "{'id':'A4E26AE7-C361-4797-B457-46A31436934E','type':'listenbrainz','name':'Uppercase','apiRoot':'https://upper.example/1'}]}");

        const ScrobbleDestinationSet set = fromJson(document);
        NT_COMPARE(set.items.size(), std::size_t{2});
        NT_VERIFY(set.find("custom-9") == nullptr);
        NT_VERIFY(set.find("A4E26AE7-C361-4797-B457-46A31436934E") == nullptr);
        NT_VERIFY(tokenSettingKey("custom-9").empty());
        NT_VERIFY(tokenSettingKey("A4E26AE7-C361-4797-B457-46A31436934E").empty());
    }

    void storedAddressesAreNormalizedOnLoad()
    {
        // Written by an older build or by hand: valid, but not in the canonical
        // form every other path stores.
        const std::string document = json(
            "{'version':1,'destinations':["
            "{'id':'6f1c2d81-9a4e-4b77-a0d3-1f2e3c4b5a69','type':'listenbrainz','name':'Bare',"
            "'apiRoot':'https://koito.example'},"
            "{'id':'8c2b7f10-3d55-4e91-9a6c-7b8d9e0f1a23','type':'listenbrainz','name':'Slashed',"
            "'apiRoot':'https://other.example/music/'}]}");

        const ScrobbleDestinationSet set = fromJson(document);
        NT_COMPARE(set.find("6f1c2d81-9a4e-4b77-a0d3-1f2e3c4b5a69")->apiRoot,
            std::string("https://koito.example/1"));
        NT_COMPARE(set.find("8c2b7f10-3d55-4e91-9a6c-7b8d9e0f1a23")->apiRoot,
            std::string("https://other.example/music/1"));
    }

    void storedAddressesThatCannotNormalizeAreDiscarded()
    {
        // Each of these is refused by the Add flow. Loading one would send a token
        // somewhere the user was never allowed to type.
        const std::string document = json(
            "{'version':1,'destinations':["
            "{'id':'11111111-1111-4111-8111-111111111111','type':'listenbrainz','name':'Scheme',"
            "'apiRoot':'ftp://koito.example/1'},"
            "{'id':'22222222-2222-4222-8222-222222222222','type':'listenbrainz','name':'Credentials',"
            "'apiRoot':'https://user:secret@koito.example/1'},"
            "{'id':'33333333-3333-4333-8333-333333333333','type':'listenbrainz','name':'Query',"
            "'apiRoot':'https://koito.example/1?to=elsewhere'},"
            "{'id':'44444444-4444-4444-8444-444444444444','type':'listenbrainz','name':'Fine',"
            "'apiRoot':'https://koito.example/1'}]}");

        const ScrobbleDestinationSet set = fromJson(document);
        NT_VERIFY(set.find("11111111-1111-4111-8111-111111111111") == nullptr);
        NT_VERIFY(set.find("22222222-2222-4222-8222-222222222222") == nullptr);
        NT_VERIFY(set.find("33333333-3333-4333-8333-333333333333") == nullptr);
        NT_COMPARE(set.items.size(), std::size_t{3});
    }

    void orphanTokenKeysExcludeLoadedDestinations()
    {
        const std::string validId = "55555555-5555-4555-8555-555555555555";
        const std::string discardedId = "66666666-6666-4666-8666-666666666666";
        const std::string document = json(
            "{'version':1,'destinations':["
            "{'id':'55555555-5555-4555-8555-555555555555','type':'listenbrainz','name':'Valid',"
            "'apiRoot':'https://valid.example/1'},"
            "{'id':'66666666-6666-4666-8666-666666666666','type':'listenbrainz','name':'Discarded',"
            "'apiRoot':'ftp://discarded.example/1'}]}");

        const ScrobbleDestinationSet loaded = fromJson(document);
        NT_VERIFY(loaded.find(validId) != nullptr);
        NT_VERIFY(loaded.find(discardedId) == nullptr);

        const std::string validKey = tokenSettingKey(validId);
        const std::string discardedKey = tokenSettingKey(discardedId);
        const std::string tokenShapedUnrelated = customTokenSettingPrefix() + validId + ".backup.token";
        const std::string reservedShaped = customTokenSettingPrefix() + lastFmId() + ".token";
        NT_COMPARE(orphanTokenKeys({validKey, discardedKey, tokenShapedUnrelated, reservedShaped,
                                    "listenbrainz.token"}, loaded),
            (std::vector<std::string>{discardedKey}));
    }

    void lastFmHasNoTokenKeyOfItsOwn()
    {
        // Last.fm stores a session key, not a token, so it has no token row. A
        // caller that wrote under this key would put a credential where nothing
        // reads it and nothing clears it.
        NT_VERIFY(tokenSettingKey(lastFmId()).empty());
    }

    void disablingReservedDestinationUpdatesCentralDocument()
    {
        ScrobbleDestinationSet set = defaults();
        NT_VERIFY(set.setEnabled(lastFmId(), true));

        std::unordered_map<std::string, std::string> settings;
        save([&settings](const std::string &key, const std::string &value) { settings[key] = value; }, set);

        NT_COMPARE(settings["lastfm.enabled"], std::string("true"));
        ScrobbleDestinationSet reloaded = load([&settings](const std::string &key) {
            auto it = settings.find(key);
            return it == settings.end() ? std::string{} : it->second;
        });
        NT_VERIFY(reloaded.find(lastFmId())->enabled);

        NT_VERIFY(reloaded.setEnabled(lastFmId(), false));
        save([&settings](const std::string &key, const std::string &value) { settings[key] = value; }, reloaded);

        NT_COMPARE(settings["lastfm.enabled"], std::string("false"));
        reloaded = load([&settings](const std::string &key) {
            auto it = settings.find(key);
            return it == settings.end() ? std::string{} : it->second;
        });
        NT_VERIFY(!reloaded.find(lastFmId())->enabled);
    }

    void degradesToDefaultsOnGarbage_data()
    {
        nt::addRow("empty", std::string{});
        nt::addRow("not json", std::string("this is not json"));
        nt::addRow("json array", std::string("[1,2,3]"));
        nt::addRow("no destinations key", json("{'version':1}"));
        nt::addRow("empty destinations", json("{'version':1,'destinations':[]}"));
    }

    void degradesToDefaultsOnGarbage()
    {
        const auto &document = nt::fetch<std::string>();

        const ScrobbleDestinationSet set = fromJson(document);
        NT_COMPARE(set.items.size(), std::size_t{2});
        NT_VERIFY(set.find(lastFmId()) != nullptr);
        NT_VERIFY(set.find(listenBrainzId()) != nullptr);
    }

    void tokenKeysArePerDestination()
    {
        // Official ListenBrainz keeps its long-standing key, so upgrading does not
        // silently lose a configured token.
        NT_COMPARE(tokenSettingKey(listenBrainzId()), std::string("listenbrainz.token"));
        const std::string first = "7ba96314-64ba-4bf7-8fb4-e3b2a1c21f9a";
        const std::string second = "2e16ad27-e5d4-4c76-b143-53e9cb1b678a";
        NT_COMPARE(tokenSettingKey(first), "scrobble.destination." + first + ".token");
        NT_VERIFY(tokenSettingKey(first) != tokenSettingKey(second));
    }
};

NT_MAIN(ScrobbleDestinationsTest)
