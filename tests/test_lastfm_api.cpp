#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "scrobble/LastFmApi.h"

#include <string>
#include <string_view>
#include <vector>

class LastFmApiTest final {
public:
    NT_SUITE(LastFmApiTest)
        NT_CASE(signsAuthSessionExample)
        NT_CASE(signatureExcludesFormatAndCallback)
        NT_CASE(signatureSortsIndexedNamesLiterally)
        NT_CASE(formBodyEncodesUtf8AndArrayNames)
        NT_CASE(formBodyEncodesPlusAsPercent2B)
        NT_CASE(parsesAuthTokenSuccess)
        NT_CASE(parsesAuthSessionSuccess)
        NT_CASE(parsesScrobbleSuccess)
        NT_CASE(parsesMixedAcceptedAndIgnoredScrobbles)
        NT_CASE(parsesFailedResponse)
        NT_CASE(mapsRetryPolicy)
        NT_CASE(validatesMetadataWithoutFilenameFallback)
    NT_END_SUITE()

    void signsAuthSessionExample()
    {
        LastFmApi::Params params;
        LastFmApi::addParam(params, "api_key", "xxxxxxxxxx");
        LastFmApi::addParam(params, "method", "auth.getSession");
        LastFmApi::addParam(params, "token", "yyyyyy");

        const std::string expected =
            nt::md5Hex("api_keyxxxxxxxxxxmethodauth.getSessiontokenyyyyyyilovecher");
        NT_COMPARE(LastFmApi::signature(params, "ilovecher"), expected);
    }

    void signatureExcludesFormatAndCallback()
    {
        LastFmApi::Params params;
        LastFmApi::addParam(params, "api_key", "key");
        LastFmApi::addParam(params, "format", "json");
        LastFmApi::addParam(params, "callback", "cb");
        LastFmApi::addParam(params, "method", "auth.getToken");

        LastFmApi::Params withoutExcluded;
        LastFmApi::addParam(withoutExcluded, "api_key", "key");
        LastFmApi::addParam(withoutExcluded, "method", "auth.getToken");
        NT_COMPARE(LastFmApi::signature(params, "secret"), LastFmApi::signature(withoutExcluded, "secret"));
    }

    void signatureSortsIndexedNamesLiterally()
    {
        LastFmApi::Params params;
        LastFmApi::addParam(params, "artist[1]", "one");
        LastFmApi::addParam(params, "artist[10]", "ten");
        LastFmApi::addParam(params, "artist[0]", "zero");

        const std::string expected =
            nt::md5Hex("artist[0]zeroartist[10]tenartist[1]onesecret");
        NT_COMPARE(LastFmApi::signature(params, "secret"), expected);
    }

    void formBodyEncodesUtf8AndArrayNames()
    {
        LastFmApi::Params params;
        LastFmApi::addParam(params, "artist[0]", "Bj\xC3\xB6rk");
        LastFmApi::addParam(params, "track[0]", "A Song");

        const std::string body = LastFmApi::formBody(params);
        NT_VERIFY(body.find("artist[0]=Bj%C3%B6rk") != std::string::npos);
        NT_VERIFY(body.find("track[0]=A%20Song") != std::string::npos);
    }

    void formBodyEncodesPlusAsPercent2B()
    {
        // '+' in a parameter value must be percent-encoded as %2B in the POST body,
        // not left as a literal '+' (which servers decode as a space under
        // application/x-www-form-urlencoded, diverging from the bytes that were
        // MD5-signed and causing error 13 "Invalid method signature").
        LastFmApi::Params params;
        LastFmApi::addParam(params, "artist", "C++");
        LastFmApi::addParam(params, "track", "a+b");
        const std::string body = LastFmApi::formBody(params);
        // '+' must be %2B, never a literal '+' or a space.
        NT_VERIFY(body.find("artist=C%2B%2B") != std::string::npos);
        NT_VERIFY(body.find("track=a%2Bb") != std::string::npos);
        NT_VERIFY(body.find("artist=C++") == std::string::npos);
        NT_VERIFY(body.find("track=a+b") == std::string::npos);
    }

    void parsesAuthTokenSuccess()
    {
        const std::string_view xml = R"(<lfm status="ok"><token>cf45fe5a3e3cebe168480a086d7fe481</token></lfm>)";
        const LastFmApi::Response response = LastFmApi::parseXml(xml);
        NT_VERIFY(response.parsed);
        NT_VERIFY(response.ok);
        NT_COMPARE(response.token, std::string("cf45fe5a3e3cebe168480a086d7fe481"));
    }

    void parsesAuthSessionSuccess()
    {
        const std::string_view xml = R"(<lfm status="ok"><session><name>MyLastFMUsername</name><key>d580d57f32848f5dcf574d1ce18d78b2</key><subscriber>0</subscriber></session></lfm>)";
        const LastFmApi::Response response = LastFmApi::parseXml(xml);
        NT_VERIFY(response.parsed);
        NT_VERIFY(response.ok);
        NT_COMPARE(response.sessionName, std::string("MyLastFMUsername"));
        NT_COMPARE(response.sessionKey, std::string("d580d57f32848f5dcf574d1ce18d78b2"));
    }

    void parsesScrobbleSuccess()
    {
        const std::string_view xml = R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><track corrected="0">Test Track</track><ignoredMessage code="0"></ignoredMessage></scrobble></scrobbles></lfm>)";
        const LastFmApi::Response response = LastFmApi::parseXml(xml);
        NT_VERIFY(response.parsed);
        NT_VERIFY(response.ok);
        NT_COMPARE(response.accepted, 1);
        NT_COMPARE(response.ignored, 0);
        NT_COMPARE(response.ignoredCodes, std::vector<int>{0});
    }

    void parsesMixedAcceptedAndIgnoredScrobbles()
    {
        const std::string_view xml = R"(<lfm status="ok"><scrobbles accepted="1" ignored="1"><scrobble><track corrected="0">First</track><ignoredMessage code="0"></ignoredMessage></scrobble><scrobble><track corrected="0">Second</track><ignoredMessage code="3">Timestamp was too old</ignoredMessage></scrobble></scrobbles></lfm>)";
        const LastFmApi::Response response = LastFmApi::parseXml(xml);
        NT_VERIFY(response.parsed);
        NT_VERIFY(response.ok);
        NT_COMPARE(response.accepted, 1);
        NT_COMPARE(response.ignored, 1);
        NT_COMPARE(response.ignoredCodes, (std::vector<int>{0, 3}));

        // A scrobble entry that omits ignoredMessage still preserves per-item ordering as code 0.
        const std::string_view implicitZero = R"(<lfm status="ok"><scrobbles accepted="1" ignored="1"><scrobble><track corrected="0">First</track></scrobble><scrobble><track corrected="0">Second</track><ignoredMessage code="3">Too old</ignoredMessage></scrobble></scrobbles></lfm>)";
        const LastFmApi::Response implicitResponse = LastFmApi::parseXml(implicitZero);
        NT_VERIFY(implicitResponse.parsed);
        NT_VERIFY(implicitResponse.ok);
        NT_COMPARE(implicitResponse.ignoredCodes, (std::vector<int>{0, 3}));
    }

    void parsesFailedResponse()
    {
        const std::string_view xml = R"(<lfm status="failed"><error code="9">Invalid session key</error></lfm>)";
        const LastFmApi::Response response = LastFmApi::parseXml(xml);
        NT_VERIFY(response.parsed);
        NT_VERIFY(!response.ok);
        NT_COMPARE(response.errorCode, 9);
        NT_COMPARE(response.errorMessage, std::string("Invalid session key"));
    }

    void mapsRetryPolicy()
    {
        LastFmApi::Response response;
        response.parsed = true;
        response.errorCode = 11;
        NT_COMPARE(LastFmApi::scrobbleFailureAction(response, false), LastFmApi::FailureAction::RetryLater);
        response.errorCode = 16;
        NT_COMPARE(LastFmApi::scrobbleFailureAction(response, false), LastFmApi::FailureAction::RetryLater);
        response.errorCode = 9;
        NT_COMPARE(LastFmApi::scrobbleFailureAction(response, false), LastFmApi::FailureAction::Reauthenticate);
        response.errorCode = 6;
        NT_COMPARE(LastFmApi::scrobbleFailureAction(response, false), LastFmApi::FailureAction::DropSubmitted);
        // An answer that names no known reason keeps the listens.
        for (const int code : {0, 2, 999}) {
            response.errorCode = code;
            NT_COMPARE(LastFmApi::scrobbleFailureAction(response, false), LastFmApi::FailureAction::RetryLater);
        }
        NT_COMPARE(LastFmApi::scrobbleFailureAction(response, true), LastFmApi::FailureAction::RetryLater);
    }

    void validatesMetadataWithoutFilenameFallback()
    {
        Track track;
        track.filename = "filename-title.flac";
        track.albumArtistName = "Album Artist";
        NT_VERIFY(!LastFmApi::hasMinimumMetadata(track));

        track.title = "Tagged Title";
        NT_VERIFY(LastFmApi::hasMinimumMetadata(track));

        track.durationMs = 30000;
        NT_VERIFY(LastFmApi::isKnownTooShortToScrobble(track));
        track.durationMs = 31000;
        NT_VERIFY(!LastFmApi::isKnownTooShortToScrobble(track));
    }
};

NT_MAIN(LastFmApiTest)
