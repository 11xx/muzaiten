#include "scrobble/LastFmApi.h"

#include <QCryptographicHash>
#include <QTest>

class LastFmApiTest final : public QObject {
    Q_OBJECT

private slots:
    void signsAuthSessionExample();
    void signatureExcludesFormatAndCallback();
    void signatureSortsIndexedNamesLiterally();
    void formBodyEncodesUtf8AndArrayNames();
    void formBodyEncodesPlusAsPercent2B();
    void parsesAuthTokenSuccess();
    void parsesAuthSessionSuccess();
    void parsesScrobbleSuccess();
    void parsesMixedAcceptedAndIgnoredScrobbles();
    void parsesFailedResponse();
    void mapsRetryPolicy();
    void validatesMetadataWithoutFilenameFallback();
};

void LastFmApiTest::signsAuthSessionExample()
{
    LastFmApi::Params params;
    LastFmApi::addParam(params, "api_key", "xxxxxxxxxx");
    LastFmApi::addParam(params, "method", "auth.getSession");
    LastFmApi::addParam(params, "token", "yyyyyy");

    const std::string expected =
        QCryptographicHash::hash(QByteArrayLiteral("api_keyxxxxxxxxxxmethodauth.getSessiontokenyyyyyyilovecher"), QCryptographicHash::Md5).toHex().toStdString();
    QCOMPARE(LastFmApi::signature(params, "ilovecher"), expected);
}

void LastFmApiTest::signatureExcludesFormatAndCallback()
{
    LastFmApi::Params params;
    LastFmApi::addParam(params, "api_key", "key");
    LastFmApi::addParam(params, "format", "json");
    LastFmApi::addParam(params, "callback", "cb");
    LastFmApi::addParam(params, "method", "auth.getToken");

    LastFmApi::Params withoutExcluded;
    LastFmApi::addParam(withoutExcluded, "api_key", "key");
    LastFmApi::addParam(withoutExcluded, "method", "auth.getToken");
    QCOMPARE(LastFmApi::signature(params, "secret"), LastFmApi::signature(withoutExcluded, "secret"));
}

void LastFmApiTest::signatureSortsIndexedNamesLiterally()
{
    LastFmApi::Params params;
    LastFmApi::addParam(params, "artist[1]", "one");
    LastFmApi::addParam(params, "artist[10]", "ten");
    LastFmApi::addParam(params, "artist[0]", "zero");

    const std::string expected =
        QCryptographicHash::hash(QByteArrayLiteral("artist[0]zeroartist[10]tenartist[1]onesecret"), QCryptographicHash::Md5).toHex().toStdString();
    QCOMPARE(LastFmApi::signature(params, "secret"), expected);
}

void LastFmApiTest::formBodyEncodesUtf8AndArrayNames()
{
    LastFmApi::Params params;
    LastFmApi::addParam(params, "artist[0]", "Bj\xC3\xB6rk");
    LastFmApi::addParam(params, "track[0]", "A Song");

    const std::string body = LastFmApi::formBody(params);
    QVERIFY(body.find("artist[0]=Bj%C3%B6rk") != std::string::npos);
    QVERIFY(body.find("track[0]=A%20Song") != std::string::npos);
}

void LastFmApiTest::formBodyEncodesPlusAsPercent2B()
{
    // '+' in a parameter value must be percent-encoded as %2B in the POST body,
    // not left as a literal '+' (which servers decode as a space under
    // application/x-www-form-urlencoded, diverging from the bytes that were
    // MD5-signed and causing error 13 "Invalid method signature").
    LastFmApi::Params params;
    LastFmApi::addParam(params, "artist", "C++");
    LastFmApi::addParam(params, "track", "a+b");
    const std::string body = LastFmApi::formBody(params);
    // '+' must be %2B — never a literal '+' or a space
    QVERIFY(body.find("artist=C%2B%2B") != std::string::npos);
    QVERIFY(body.find("track=a%2Bb") != std::string::npos);
    QVERIFY(body.find("artist=C++") == std::string::npos);
    QVERIFY(body.find("track=a+b") == std::string::npos);
}

void LastFmApiTest::parsesAuthTokenSuccess()
{
    const std::string_view xml = R"(<lfm status="ok"><token>cf45fe5a3e3cebe168480a086d7fe481</token></lfm>)";
    const LastFmApi::Response response = LastFmApi::parseXml(xml);
    QVERIFY(response.parsed);
    QVERIFY(response.ok);
    QCOMPARE(response.token, std::string("cf45fe5a3e3cebe168480a086d7fe481"));
}

void LastFmApiTest::parsesAuthSessionSuccess()
{
    const std::string_view xml = R"(<lfm status="ok"><session><name>MyLastFMUsername</name><key>d580d57f32848f5dcf574d1ce18d78b2</key><subscriber>0</subscriber></session></lfm>)";
    const LastFmApi::Response response = LastFmApi::parseXml(xml);
    QVERIFY(response.parsed);
    QVERIFY(response.ok);
    QCOMPARE(response.sessionName, std::string("MyLastFMUsername"));
    QCOMPARE(response.sessionKey, std::string("d580d57f32848f5dcf574d1ce18d78b2"));
}

void LastFmApiTest::parsesScrobbleSuccess()
{
    const std::string_view xml = R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><track corrected="0">Test Track</track><ignoredMessage code="0"></ignoredMessage></scrobble></scrobbles></lfm>)";
    const LastFmApi::Response response = LastFmApi::parseXml(xml);
    QVERIFY(response.parsed);
    QVERIFY(response.ok);
    QCOMPARE(response.accepted, 1);
    QCOMPARE(response.ignored, 0);
    QCOMPARE(response.ignoredCodes, std::vector<int>{0});
}

void LastFmApiTest::parsesMixedAcceptedAndIgnoredScrobbles()
{
    const std::string_view xml = R"(<lfm status="ok"><scrobbles accepted="1" ignored="1"><scrobble><track corrected="0">First</track><ignoredMessage code="0"></ignoredMessage></scrobble><scrobble><track corrected="0">Second</track><ignoredMessage code="3">Timestamp was too old</ignoredMessage></scrobble></scrobbles></lfm>)";
    const LastFmApi::Response response = LastFmApi::parseXml(xml);
    QVERIFY(response.parsed);
    QVERIFY(response.ok);
    QCOMPARE(response.accepted, 1);
    QCOMPARE(response.ignored, 1);
    QCOMPARE(response.ignoredCodes, (std::vector<int>{0, 3}));

    // A scrobble entry that omits ignoredMessage still preserves per-item ordering as code 0.
    const std::string_view implicitZero = R"(<lfm status="ok"><scrobbles accepted="1" ignored="1"><scrobble><track corrected="0">First</track></scrobble><scrobble><track corrected="0">Second</track><ignoredMessage code="3">Too old</ignoredMessage></scrobble></scrobbles></lfm>)";
    const LastFmApi::Response implicitResponse = LastFmApi::parseXml(implicitZero);
    QVERIFY(implicitResponse.parsed);
    QVERIFY(implicitResponse.ok);
    QCOMPARE(implicitResponse.ignoredCodes, (std::vector<int>{0, 3}));
}

void LastFmApiTest::parsesFailedResponse()
{
    const std::string_view xml = R"(<lfm status="failed"><error code="9">Invalid session key</error></lfm>)";
    const LastFmApi::Response response = LastFmApi::parseXml(xml);
    QVERIFY(response.parsed);
    QVERIFY(!response.ok);
    QCOMPARE(response.errorCode, 9);
    QCOMPARE(response.errorMessage, std::string("Invalid session key"));
}

void LastFmApiTest::mapsRetryPolicy()
{
    LastFmApi::Response response;
    response.parsed = true;
    response.errorCode = 11;
    QCOMPARE(LastFmApi::scrobbleFailureAction(response, false), LastFmApi::FailureAction::RetryLater);
    response.errorCode = 16;
    QCOMPARE(LastFmApi::scrobbleFailureAction(response, false), LastFmApi::FailureAction::RetryLater);
    response.errorCode = 9;
    QCOMPARE(LastFmApi::scrobbleFailureAction(response, false), LastFmApi::FailureAction::Reauthenticate);
    response.errorCode = 6;
    QCOMPARE(LastFmApi::scrobbleFailureAction(response, false), LastFmApi::FailureAction::DropSubmitted);
    QCOMPARE(LastFmApi::scrobbleFailureAction(response, true), LastFmApi::FailureAction::RetryLater);
}

void LastFmApiTest::validatesMetadataWithoutFilenameFallback()
{
    Track track;
    track.filename = "filename-title.flac";
    track.albumArtistName = "Album Artist";
    QVERIFY(!LastFmApi::hasMinimumMetadata(track));

    track.title = "Tagged Title";
    QVERIFY(LastFmApi::hasMinimumMetadata(track));

    track.durationMs = 30000;
    QVERIFY(LastFmApi::isKnownTooShortToScrobble(track));
    track.durationMs = 31000;
    QVERIFY(!LastFmApi::isKnownTooShortToScrobble(track));
}

QTEST_MAIN(LastFmApiTest)
#include "test_lastfm_api.moc"
