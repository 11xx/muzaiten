#include <sstream>
#include <any>
#define private public
#include "app/AppCore.h"
#undef private
#include "RuntimeFixture.h"

#include "core/MetadataBlob.h"
#include "db/Database.h"
#include "db/SettingsStore.h"
#include "playback/PlaybackBackend.h"
#include "player/PlayerCore.h"
#include "reco/RadioSession.h"
#include "reco/TasteProfile.h"
#include "scrobble/ListenHistoryStore.h"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QtTest>

#include <algorithm>
#include <tuple>

namespace {

class FakePlayback final : public PlaybackBackend {
public:
    void setProfile(const PlaybackProfile &) override {}
    void play(const std::string &url) override { m_source = QString::fromStdString(url); m_state = State::Playing; }
    void prepareNext(const std::string &) override {}
    void pause() override { m_state = State::Paused; }
    void resume() override { m_state = State::Playing; }
    void stop() override { m_source.clear(); m_state = State::Stopped; }
    void seek(std::int64_t) override {}
    void setVolume(double) override {}
    State state() const override { return m_state; }
    bool hasSource() const override { return !m_source.isEmpty(); }
    std::int64_t position() const override { return 0; }
    std::int64_t duration() const override { return 180000; }
private:
    QString m_source;
    State m_state = State::Stopped;
};

bool writeBytes(const QString &path, const QByteArray &bytes)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

QJsonObject savedState(AppCore &core)
{
    const std::string val = core.settings()->setting("radio.session.state");
    return QJsonDocument::fromJson(QByteArray(val.data(), static_cast<qsizetype>(val.size()))).object();
}

} // namespace

class TasteRadioAppCoreTest final : public QObject {
    Q_OBJECT
private slots:
    void initTestCase()
    {
        const auto environment = QProcessEnvironment::systemEnvironment();
        for (const QString &key : environment.keys()) {
            if (key.startsWith(QLatin1String("MUZAITEN_")) && key != QLatin1String("MUZAITEN_TASTE_EVIDENCE")) {
                qunsetenv(key.toUtf8().constData());
            }
        }
    }

    void init()
    {
        const QString evidence = qEnvironmentVariable("MUZAITEN_TASTE_EVIDENCE");
        m_root = std::make_unique<QTemporaryDir>(evidence.isEmpty()
            ? QDir::tempPath() + QStringLiteral("/taste-core-XXXXXX")
            : evidence + QStringLiteral("/core-XXXXXX"));
        QVERIFY(m_root->isValid());
        m_root->setAutoRemove(evidence.isEmpty());
        qputenv("MUZAITEN_STATE_ROOT", m_root->path().toUtf8());
    }

    void startRestoreStop()
    {
        TasteProfile source;
        source.genres = {{"bebop", 0.6}, {"noise", 0.4}};
        std::string error;
        const QString name = QStringLiteral("Named source seed");
        const std::string nameStd = name.toStdString();
        std::vector<Track> queue;
        QJsonObject saved;
        {
            RuntimeFixture runtime([] { return new FakePlayback; });
            QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
            AppCore &core = runtime.core();
            QVERIFY(core.directDevices() == nullptr);
            QVERIFY(QDir(m_root->path()).mkpath(QStringLiteral("music")));
            for (int i = 0; i < 16; ++i) {
                Track track;
                const QString qpath = m_root->filePath(QStringLiteral("music/%1.flac").arg(i));
                track.path = qpath.toStdString();
                track.parentDir = m_root->filePath(QStringLiteral("music")).toStdString();
                track.filename = QFileInfo(qpath).fileName().toStdString();
                track.title = "Synthetic track " + std::to_string(i);
                track.artistName = track.albumArtistName = "Synthetic artist " + std::to_string(i);
                track.albumTitle = "Synthetic album " + std::to_string(i);
                track.durationMs = 180000;
                track.codec = "flac";
                MetadataBlob::FullMetadata metadata;
                metadata.tags.emplace("GENRE", std::vector<std::string>{"Bebop"});
                const auto encoded = MetadataBlob::encode(metadata);
                track.fullMetadataBlob = encoded.data;
                track.fullMetadataRawSize = encoded.rawSize;
                QVERIFY(writeBytes(qpath, "fake playback fixture\n"));
                QVERIFY2(core.database()->upsertTrack(track), core.database()->lastError().c_str());
            }
            QVERIFY(core.database()->setGenreAlias("bebop", "rock'n'roll"));
            QVERIFY(core.database()->setGenreAlias("noise", "noise/drone"));
            core.database()->setSetting("radio.exploration", "0");
            core.database()->setSetting("radio.batchSize", "2");
            // No refill: the opening batch is the whole queue once the start settles.
            core.setRadioRefillThreshold(0);
            QVERIFY2(TasteProfiles::importProfile(nameStd, source, false, false, &error), error.c_str());
            QVERIFY(!core.player()->radioActive());
            QVERIFY(core.handleIpcCommand(QStringLiteral("start-taste-radio"), muzaiten::native::Json::object()).contains("error"));
            QCOMPARE(muzaiten::jsonqt::qstr(core.handleIpcCommand(QStringLiteral("start-taste-radio"),
                         muzaiten::native::Json{{"name", nameStd}}), "radio"), QStringLiteral("started"));
            QTRY_VERIFY_WITH_TIMEOUT(core.player()->radioActive() && !core.radioLoading(), 10000);
            QCOMPARE(core.activeTasteSeedName(), name);
            queue = core.player()->queue();
            QCOMPARE(queue.size(), std::size_t{2});
            saved = savedState(core);
            QCOMPARE(saved.value(QStringLiteral("kind")).toString(), QStringLiteral("taste"));
            const QJsonObject seed = saved.value(QStringLiteral("tasteSeed")).toObject();
            QCOMPARE(seed.value(QStringLiteral("name")).toString(), name);
            TasteProfile canonical;
            const QByteArray seedBytes = QJsonDocument(seed.value(QStringLiteral("profile")).toObject()).toJson();
            QVERIFY(TasteProfiles::parse(std::string_view(seedBytes.constData(), static_cast<std::size_t>(seedBytes.size())), &canonical, &error));
            QCOMPARE(canonical.genres, (std::map<std::string, double>{{"rock'n'roll", 1.0}}));
            for (const Track &track : queue) {
                QVERIFY(core.radioPickReason(QString::fromStdString(track.path)).contains(name));
            }
            QVERIFY(writeBytes(m_root->filePath(QStringLiteral("saved-session.json")), QJsonDocument(saved).toJson()));
            QVERIFY(TasteProfiles::remove(nameStd, &error));
            QCOMPARE(core.activeTasteSeedName(), name);
        }
        {
            RuntimeFixture runtime([] { return new FakePlayback; });
            QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
            AppCore &core = runtime.core();
            core.player()->resetQueue(queue, 0);
            core.maybeRestoreRadioSession();
            QTRY_VERIFY_WITH_TIMEOUT(core.player()->radioActive(), 10000);
            QCOMPARE(core.activeTasteSeedName(), name);
            const QByteArray expectedProfile = QJsonDocument(saved.value(QStringLiteral("tasteSeed"))
                .toObject().value(QStringLiteral("profile")).toObject()).toJson();
            QCOMPARE(core.m_radioSession->tasteProfileBytes(),
                     std::string(expectedProfile.constData(), static_cast<std::size_t>(expectedProfile.size())));
            const auto picks = core.m_radioSession->nextTracks(1, {}, [&core](const std::string &path) {
                return core.database()->trackForPath(path);
            });
            QCOMPARE(picks.size(), std::size_t{1});
            QVERIFY(core.radioPickReason(QString::fromStdString(picks.front().path)).contains(name));
            core.recordRadioPicks(picks);
            QVERIFY(runtime.flushHistory());
            const auto history = core.listenHistory()->radioPickEvents();
            QVERIFY(!history.empty());
            for (const auto &event : history) {
                QVERIFY(std::ranges::any_of(event.components, [&nameStd](const auto &component) {
                    return component.name == "taste seed: " + nameStd;
                }));
            }
            core.stopRadio();
            QVERIFY(!core.player()->radioActive());
            QVERIFY(core.activeTasteSeedName().isEmpty());
            QVERIFY(core.settings()->setting("radio.session.state").empty());
            QCOMPARE(core.startTasteRadio(name), AppCore::TasteRadioStart::Unavailable);
            QVERIFY(runtime.flushHistory());
            QCOMPARE(core.listenHistory()->radioPickEvents().size(), history.size());
        }
    }

    void nearLimitSeedThatGrowsUnderAliases()
    {
        std::string error;
        // 256 two-byte-letter genres at exactly representable 1/256 shares, padded
        // with decades until the accepted profile sits just under the bound.
        // Aliasing one genre to a placeholder drops it, and renormalizing 255
        // shares to 1/255 lengthens every remaining number.
        const QString letters = QStringLiteral("αβγδεζηθικλμνξοπρστυφχψω");
        TasteProfile seed;
        for (int i = 0; i < 256; ++i) {
            QString label = QString(letters.at(i / 24)) + letters.at(i % 24);
            label += QString(98, letters.at(0));
            seed.genres.emplace(label.toStdString(), 1.0 / 256.0);
        }
        std::string accepted;
        for (int decades = 1; decades <= 199; ++decades) {
            TasteProfile candidate = seed;
            candidate.decades.clear();
            for (int i = 0; i < decades; ++i) {
                candidate.decades.insert_or_assign(std::to_string(1000 + 10 * i), 1.0 / decades);
            }
            std::string bytes;
            if (!TasteProfiles::encode(candidate, &bytes, &error)) {
                break;
            }
            accepted = bytes;
            seed.decades = candidate.decades;
        }
        QVERIFY2(!accepted.empty(), error.c_str());
        const std::string dropped = seed.genres.begin()->first;
        const TasteProfile canonical = TasteProfiles::withAliases(seed, {{dropped, "other"}});
        QCOMPARE(canonical.genres.size(), std::size_t{255});
        std::string renormalized;
        QVERIFY(!TasteProfiles::encode(canonical, &renormalized, &error));
        qInfo("accepted %lld bytes; renormalized under the alias: %s",
              static_cast<long long>(accepted.size()), error.c_str());
        QVERIFY(static_cast<std::int64_t>(accepted.size()) <= TasteProfiles::MaximumBytes);
        QVERIFY(!TasteProfiles::exceedsBound(seed));
        QVERIFY(TasteProfiles::exceedsBound(canonical));

        RuntimeFixture runtime([] { return new FakePlayback; });

        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));

        AppCore &core = runtime.core();
        QVERIFY(QDir(m_root->path()).mkpath(QStringLiteral("music")));
        for (int i = 0; i < 4; ++i) {
            Track track;
            const QString qpath = m_root->filePath(QStringLiteral("music/%1.flac").arg(i));
            track.path = qpath.toStdString();
            track.parentDir = m_root->filePath(QStringLiteral("music")).toStdString();
            track.filename = QFileInfo(qpath).fileName().toStdString();
            track.title = "Synthetic track " + std::to_string(i);
            track.artistName = track.albumArtistName = "Synthetic artist " + std::to_string(i);
            track.albumTitle = "Synthetic album " + std::to_string(i);
            track.durationMs = 180000;
            track.codec = "flac";
            QVERIFY(writeBytes(qpath, "fake playback fixture\n"));
            QVERIFY2(core.database()->upsertTrack(track), core.database()->lastError().c_str());
        }
        core.database()->setSetting("radio.batchSize", "2");
        const QString name = QStringLiteral("Near the bound");
        QVERIFY2(TasteProfiles::importProfile(name.toStdString(), seed, false, false, &error), error.c_str());
        const auto start = [&core, &name] {
            return muzaiten::jsonqt::qstr(core.handleIpcCommand(QStringLiteral("start-taste-radio"),
                muzaiten::native::Json{{"name", muzaiten::jsonqt::jstr(name)}}), "radio");
        };
        // Control: without the alias the same seed starts.
        QCOMPARE(start(), QStringLiteral("started"));
        QTRY_VERIFY_WITH_TIMEOUT(core.player()->radioActive(), 10000);
        core.stopRadio();
        QVERIFY(!core.player()->radioActive());
        const std::vector<Track> queue = core.player()->queue();

        QVERIFY(core.database()->setGenreAlias(dropped, "other"));
        QCOMPARE(start(), QStringLiteral("taste-seed-too-large"));
        QVERIFY(!core.player()->radioActive());
        QVERIFY(core.activeTasteSeedName().isEmpty());
        QCOMPARE(core.player()->queue().size(), queue.size());
        QVERIFY(core.settings()->setting("radio.session.state").empty());
        QCOMPARE(muzaiten::jsonqt::qstr(core.handleIpcCommand(QStringLiteral("start-taste-radio"),
                                       muzaiten::native::Json{{"name", "Absent seed"}}), "radio"),
                 QStringLiteral("unavailable-taste-seed"));
    }

    void malformedState_data()
    {
        QTest::addColumn<QJsonValue>("seed");
        const QJsonObject valid{{QStringLiteral("format"), QStringLiteral("muzaiten-taste-profile")},
            {QStringLiteral("version"), 1}, {QStringLiteral("genres"), QJsonObject{{QStringLiteral("jazz"), 1.0}}},
            {QStringLiteral("features"), QJsonObject{}}};
        QTest::newRow("missing") << QJsonValue(QJsonObject{});
        QTest::newRow("wrong-type") << QJsonValue(QStringLiteral("seed"));
        QTest::newRow("bad-name") << QJsonValue(QJsonObject{{QStringLiteral("name"), QStringLiteral("bad/name")}, {QStringLiteral("profile"), valid}});
        for (const auto &[label, key, value] : {
                 std::tuple{"version", QStringLiteral("version"), QJsonValue(2)},
                 std::tuple{"shares", QStringLiteral("genres"), QJsonValue(QJsonObject{{QStringLiteral("jazz"), 0.7}})},
                 std::tuple{"quartiles", QStringLiteral("features"), QJsonValue(QJsonObject{{QStringLiteral("energy"),
                     QJsonObject{{QStringLiteral("q25"), 0.8}, {QStringLiteral("q50"), 0.4}, {QStringLiteral("q75"), 0.6}}}})}}) {
            QJsonObject bad = valid;
            bad.insert(key, value);
            QTest::newRow(label) << QJsonValue(QJsonObject{{QStringLiteral("name"), QStringLiteral("Seed")}, {QStringLiteral("profile"), bad}});
        }
    }

    void malformedState()
    {
        QFETCH(QJsonValue, seed);
        const QJsonObject state{{QStringLiteral("active"), true}, {QStringLiteral("kind"), QStringLiteral("taste")},
            {QStringLiteral("tasteSeed"), seed}};
        {
            SettingsStore saved(QDir(m_root->path()).filePath(QStringLiteral("state/state.sqlite")).toStdString());
            QVERIFY(saved.isOpen());
            const QByteArray docBytes = QJsonDocument(state).toJson();
            QVERIFY(saved.setSetting("radio.session.state",
                                     std::string(docBytes.constData(), static_cast<std::size_t>(docBytes.size()))));
            QVERIFY(RuntimeFixture::flushSettings(saved));
        }
        RuntimeFixture runtime([] { return new FakePlayback; });
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        AppCore &core = runtime.core();
        QTRY_VERIFY_WITH_TIMEOUT(core.settings()->setting("radio.session.state").empty(), 10000);
        QVERIFY(!core.player()->radioActive());
        QVERIFY(core.activeTasteSeedName().isEmpty());
    }
private:
    std::unique_ptr<QTemporaryDir> m_root;
};

QTEST_MAIN(TasteRadioAppCoreTest)
#include "test_taste_radio_appcore.moc"
