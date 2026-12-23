#include "ExportPublicationFixture.h"
#include "fs/FilePublish.h"
#include "reco/RadioProfile.h"
#include "native/Log.h"
#include "native/ScopeGuard.h"
#include "reco/RadioProfileExchange.h"

#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QtTest>

#include <limits>

using namespace ExportPublicationFixture;

class RadioProfileTest final : public QObject {
    Q_OBJECT

private slots:
    void init();
    void jsonRoundTrip();
    void missingStorageFallsBack();
    void legacyWeightsSeedDefaultOnce();
    void corruptStorageFallsBack();
    void writeReadRoundTrip();
    void historyCapsAtFiftySnapshots();
    void undoRedoDiscardsRedoTail();
    void profileManagementKeepsIndependentHistory();
    void exchangeRoundTrip();
    void exchangeRejects_data();
    void exchangeRejects();
    void learnedConsentAndOriginSurviveEdits();
    void legacyOriginIsConservative();
    void importPreviewAndReplace();
    void failedImportKeepsMemoryAndStorage();
    void atomicExportAndConsent();
    void exportPublishesCompleteFile();
    void exportRefusesExistingSymlink();
    void exportRefusesDestinationAppearingBeforePublication();
    void exportRefusesSymlinkAppearingBeforePublication();
    void exportRefusesDestinationWithoutHardLinks();
    void exportReplaceIsExplicitAfterDestinationAppeared();

private:
    QTemporaryDir m_temp;
};

void RadioProfileTest::init()
{
    QVERIFY(m_temp.isValid());
    qputenv("MUZAITEN_CONFIG_DIR", m_temp.path().toUtf8());
    QFile::remove(QString::fromStdString(RadioProfileStore::storagePath()));
}

void RadioProfileTest::jsonRoundTrip()
{
    RadioProfileStore store;
    RadioProfile profile = store.activeProfile();
    profile.weights.audioWeight = 4.25;
    profile.weights.skipPenalty = -8.0;
    profile.sessionDecay.decayStartTrack = 9;
    profile.sessionDecay.decayCurve = 1.0;
    QVERIFY(store.setProfiles({profile}, profile.name));
    QVERIFY(store.save());

    RadioProfileStore restored;
    QVERIFY(restored.load());
    QCOMPARE(restored.activeProfile(), profile);
}

void RadioProfileTest::missingStorageFallsBack()
{
    RadioProfileStore store;
    QVERIFY(store.load());
    QCOMPARE(store.profiles().size(), std::size_t{1});
    QCOMPARE(store.activeProfileName(), std::string("Default"));
}

void RadioProfileTest::legacyWeightsSeedDefaultOnce()
{
    TrackScorer::Weights legacyWeights = TrackScorer::defaultWeights();
    legacyWeights.audioWeight = 4.25;

    RadioProfileStore store;
    QVERIFY(store.load(TrackScorer::weightsToJson(legacyWeights)));
    QCOMPARE(store.activeProfileName(), std::string("Default"));
    QCOMPARE(store.activeProfile().weights.audioWeight, legacyWeights.audioWeight);
    QVERIFY(QFile::exists(QString::fromStdString(RadioProfileStore::storagePath())));

    TrackScorer::Weights laterLegacyWeights = TrackScorer::defaultWeights();
    laterLegacyWeights.audioWeight = 9.75;
    RadioProfileStore restored;
    QVERIFY(restored.load(TrackScorer::weightsToJson(laterLegacyWeights)));
    QCOMPARE(restored.activeProfile().weights.audioWeight, legacyWeights.audioWeight);
}

void RadioProfileTest::corruptStorageFallsBack()
{
    QFile file(QString::fromStdString(RadioProfileStore::storagePath()));
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("not json");
    file.close();

    RadioProfileStore store;
    QStringList warnings;
    auto prevSink = muzaiten::native::setLogSink([&](muzaiten::native::LogLevel level, std::string_view, std::string_view msg) {
        if (level == muzaiten::native::LogLevel::Warn) {
            warnings.push_back(QString::fromUtf8(msg.data(), static_cast<qsizetype>(msg.size())));
        }
    });
    const auto restoreSink = muzaiten::native::makeScopeGuard([&] { muzaiten::native::setLogSink(std::move(prevSink)); });
    QVERIFY(!store.load());
    QVERIFY(std::ranges::any_of(warnings, [](const QString &w) {
        return w.startsWith(QStringLiteral("Ignoring malformed radio profiles: "));
    }));
    QCOMPARE(store.profiles().size(), std::size_t{1});
    QCOMPARE(store.activeProfileName(), std::string("Default"));
}

void RadioProfileTest::writeReadRoundTrip()
{
    RadioProfileStore store;
    RadioProfile first = store.activeProfile();
    first.name = "Warm";
    RadioProfile second = first;
    second.name = "Late night";
    second.weights.energyWeight = 2.4;
    QVERIFY(store.setProfiles({first, second}, second.name));
    QVERIFY(store.save());

    RadioProfileStore restored;
    QVERIFY(restored.load());
    QCOMPARE(restored.profiles().size(), std::size_t{2});
    QCOMPARE(restored.activeProfileName(), second.name);
    QCOMPARE(restored.activeProfile(), second);
}

void RadioProfileTest::historyCapsAtFiftySnapshots()
{
    RadioProfileStore store;
    for (int value = 0; value < 60; ++value) {
        RadioProfile profile = store.activeProfile();
        profile.weights.audioWeight = static_cast<double>(value);
        QVERIFY(store.previewActiveProfile(profile));
        QVERIFY(store.commitActivePreview());
    }
    QCOMPARE(store.activeProfile().weights.audioWeight, 59.0);
    int undoCount = 0;
    while (store.undo()) {
        ++undoCount;
    }
    QCOMPARE(undoCount, RadioProfileStore::HistoryLimit - 1);
    QCOMPARE(store.activeProfile().weights.audioWeight, 10.0);
}

void RadioProfileTest::undoRedoDiscardsRedoTail()
{
    RadioProfileStore store;
    for (double value : {1.0, 2.0}) {
        RadioProfile profile = store.activeProfile();
        profile.weights.energyWeight = value;
        QVERIFY(store.previewActiveProfile(profile));
        QVERIFY(store.commitActivePreview());
    }
    QVERIFY(store.undo());
    QCOMPARE(store.activeProfile().weights.energyWeight, 1.0);
    RadioProfile profile = store.activeProfile();
    profile.weights.energyWeight = 3.0;
    QVERIFY(store.previewActiveProfile(profile));
    QVERIFY(store.commitActivePreview());
    QVERIFY(!store.canRedo());
    QCOMPARE(store.activeProfile().weights.energyWeight, 3.0);
}

void RadioProfileTest::profileManagementKeepsIndependentHistory()
{
    RadioProfileStore store;
    RadioProfile defaultProfile = store.activeProfile();
    defaultProfile.weights.tempoWeight = 2.0;
    QVERIFY(store.previewActiveProfile(defaultProfile));
    QVERIFY(store.commitActivePreview());
    QVERIFY(store.createProfile("Driving", true));
    QCOMPARE(store.activeProfileName(), std::string("Driving"));
    RadioProfile driving = store.activeProfile();
    driving.weights.energyWeight = 4.0;
    QVERIFY(store.previewActiveProfile(driving));
    QVERIFY(store.commitActivePreview());
    QVERIFY(store.setActiveProfileName("Default"));
    QCOMPARE(store.activeProfile().weights.tempoWeight, 2.0);
    QVERIFY(store.undo());
    QCOMPARE(store.activeProfile().weights.tempoWeight, TrackScorer::defaultWeights().tempoWeight);
    QVERIFY(store.setActiveProfileName("Driving"));
    QCOMPARE(store.activeProfile().weights.energyWeight, 4.0);
    QVERIFY(store.undo());
    QCOMPARE(store.activeProfile().weights.energyWeight, TrackScorer::defaultWeights().energyWeight);
}

void RadioProfileTest::exchangeRoundTrip()
{
    RadioProfile profile = RadioProfileStore::defaultProfile();
    profile.name = QString::fromUcs4(U"Evening \U0001F319 \U0001D400").toStdString();
    profile.weights.audioWeight = 4.25;
    profile.sessionDecay = {17, 1.0, 0.35, 0.6};
    std::string first;
    std::string error;
    QVERIFY2(RadioProfileExchange::encode(profile, false, &first, &error), error.c_str());
    RadioProfile parsed;
    QVERIFY2(RadioProfileExchange::parse(first, &parsed, &error), error.c_str());
    QCOMPARE(parsed.origin, RadioProfile::Origin::Manual);
    QCOMPARE(parsed.sessionDecay.decayStartTrack, 17);
    QCOMPARE(parsed.sessionDecay.decayCurve, 1.0);
    QCOMPARE(parsed.sessionDecay.noveltyDecayFloor, 0.35);
    QCOMPARE(parsed.sessionDecay.ratingDecayFloor, 0.6);
    QVERIFY(parsed.createdAtUtc.empty());
    std::string second;
    QVERIFY(RadioProfileExchange::encode(parsed, false, &second, &error));
    QCOMPARE(first, second);
    QCOMPARE(QJsonDocument::fromJson(QByteArray::fromStdString(first)).object().size(), 6);
}

void RadioProfileTest::exchangeRejects_data()
{
    QTest::addColumn<QByteArray>("bytes");
    std::string validStr;
    std::string error;
    QVERIFY(RadioProfileExchange::encode(RadioProfileStore::defaultProfile(), false, &validStr, &error));
    const QByteArray valid = QByteArray::fromStdString(validStr);
    const QJsonObject original = QJsonDocument::fromJson(valid).object();
    const auto root = [&original](const QString &key, const QJsonValue &value) {
        QJsonObject changed = original;
        changed.insert(key, value);
        return QJsonDocument(changed).toJson();
    };
    QTest::newRow("format") << root(QStringLiteral("format"), QStringLiteral("other"));
    QTest::newRow("version") << root(QStringLiteral("version"), 2);
    QTest::newRow("fractional-version") << root(QStringLiteral("version"), 1.5);
    QTest::newRow("string-version") << root(QStringLiteral("version"), QStringLiteral("1"));
    QTest::newRow("unknown-root-key") << root(QStringLiteral("history"), QJsonArray{});
    QTest::newRow("empty-name") << root(QStringLiteral("name"), QStringLiteral(""));
    QTest::newRow("trimmed-name") << root(QStringLiteral("name"), QStringLiteral(" name "));
    QTest::newRow("long-name") << root(QStringLiteral("name"), QString(201, QLatin1Char('a')));
    QTest::newRow("control-name") << root(QStringLiteral("name"), QStringLiteral("name\nline"));
    QTest::newRow("invisible-name")
        << root(QStringLiteral("name"), QStringLiteral("Default") + QChar(0x200B));
    QTest::newRow("bidi-name")
        << root(QStringLiteral("name"), QStringLiteral("Default") + QChar(0x202E));
    QTest::newRow("supplementary-tag-language")
        << root(QStringLiteral("name"), QString::fromUcs4(U"Default\U000E0001"));
    QTest::newRow("supplementary-tag-letter")
        << root(QStringLiteral("name"), QString::fromUcs4(U"Default\U000E0041"));
    QTest::newRow("supplementary-shorthand-format")
        << root(QStringLiteral("name"), QString::fromUcs4(U"Default\U0001BCA0"));
    QTest::newRow("unpaired-high-surrogate")
        << QByteArray(valid).replace("\"Default\"", "\"Default\\uD800\"");
    QTest::newRow("unpaired-low-surrogate")
        << QByteArray(valid).replace("\"Default\"", "\"Default\\uDC00\"");
    QTest::newRow("unknown-origin") << root(QStringLiteral("origin"), QStringLiteral("unknown"));
    QTest::newRow("null-weights") << root(QStringLiteral("weights"), QJsonValue(QJsonValue::Null));
    for (const QString &section : {QStringLiteral("weights"), QStringLiteral("sessionDecay")}) {
        QJsonObject nested = original.value(section).toObject();
        nested.insert(QStringLiteral("unknown"), 1);
        QTest::newRow(qPrintable(section + QStringLiteral("-unknown"))) << root(section, nested);
        nested = original.value(section).toObject();
        nested.remove(nested.keys().first());
        QTest::newRow(qPrintable(section + QStringLiteral("-missing"))) << root(section, nested);
    }
    QJsonObject weights = original.value(QStringLiteral("weights")).toObject();
    weights.insert(QStringLiteral("genreWeight"), -1.0);
    QTest::newRow("negative-weight") << root(QStringLiteral("weights"), weights);
    weights.insert(QStringLiteral("genreWeight"), QStringLiteral("3"));
    QTest::newRow("string-weight") << root(QStringLiteral("weights"), weights);
    const auto decay = [&original, &root](const QString &key, const QJsonValue &value) {
        QJsonObject nested = original.value(QStringLiteral("sessionDecay")).toObject();
        nested.insert(key, value);
        return root(QStringLiteral("sessionDecay"), nested);
    };
    QTest::newRow("start-zero") << decay(QStringLiteral("decayStartTrack"), 0);
    QTest::newRow("start-large") << decay(QStringLiteral("decayStartTrack"), 1001);
    QTest::newRow("start-fraction") << decay(QStringLiteral("decayStartTrack"), 1.5);
    QTest::newRow("curve-range") << decay(QStringLiteral("decayCurve"), 2.0);
    QTest::newRow("floor-range") << decay(QStringLiteral("noveltyDecayFloor"), -0.1);
    QTest::newRow("floor-null") << decay(QStringLiteral("ratingDecayFloor"), QJsonValue(QJsonValue::Null));
    QTest::newRow("nan") << QByteArray(valid).replace("\"decayCurve\": 0", "\"decayCurve\": NaN");
    QTest::newRow("infinity") << QByteArray(valid).replace("\"decayCurve\": 0", "\"decayCurve\": 1e999");
    QTest::newRow("truncated") << valid.left(valid.size() / 2);
    QTest::newRow("oversize") << (valid + QByteArray(RadioProfileExchange::MaximumBytes, ' '));
    QTest::newRow("duplicate") << QByteArray(valid).replace("\"version\": 1", "\"version\": 2, \"version\": 1");
    QTest::newRow("escaped-duplicate") << QByteArray(valid).replace("\"version\": 1", "\"version\": 2, \"vers\\u0069on\": 1");
    QTest::newRow("invalid-utf8") << QByteArray(valid).replace("Default", QByteArray(1, '\xff'));
}

void RadioProfileTest::exchangeRejects()
{
    QFETCH(QByteArray, bytes);
    RadioProfileStore store;
    QVERIFY(store.save());
    QFile storage(QString::fromStdString(RadioProfileStore::storagePath()));
    QVERIFY(storage.open(QIODevice::ReadOnly));
    const QByteArray before = storage.readAll();
    storage.close();
    RadioProfile parsed = store.activeProfile();
    const RadioProfile original = parsed;
    std::string error;
    QVERIFY(!RadioProfileExchange::parse(std::string_view(bytes.constData(), static_cast<std::size_t>(bytes.size())), &parsed, &error));
    QVERIFY(!error.empty());
    QCOMPARE(parsed, original);
    QVERIFY(storage.open(QIODevice::ReadOnly));
    QCOMPARE(storage.readAll(), before);
}

void RadioProfileTest::learnedConsentAndOriginSurviveEdits()
{
    RadioProfileStore store;
    RadioProfile profile = store.activeProfile();
    profile.origin = RadioProfile::Origin::Learned;
    QVERIFY(store.saveProfile("Learned", profile));
    QVERIFY(store.setActiveProfileName("Learned"));
    QVERIFY(store.renameActiveProfile("Renamed"));
    QVERIFY(store.createProfile("Copy", true));
    profile = store.activeProfile();
    profile.weights.energyWeight = 4.0;
    QVERIFY(store.previewActiveProfile(profile));
    QVERIFY(store.commitActivePreview());
    QVERIFY(store.save());
    RadioProfileStore restored;
    QVERIFY(restored.load());
    QCOMPARE(restored.activeProfile().origin, RadioProfile::Origin::Learned);
    std::string bytes;
    std::string error;
    QVERIFY(!RadioProfileExchange::encode(restored.activeProfile(), false, &bytes, &error));
    QVERIFY(RadioProfileExchange::encode(restored.activeProfile(), true, &bytes, &error));
    QVERIFY(restored.resetActiveProfile());
    QCOMPARE(restored.activeProfile().origin, RadioProfile::Origin::Manual);
    QVERIFY(restored.undo());
    QCOMPARE(restored.activeProfile().origin, RadioProfile::Origin::Learned);
    profile.origin = RadioProfile::Origin::Manual;
    profile.weights.genreWeight = std::numeric_limits<double>::quiet_NaN();
    QVERIFY(!RadioProfileExchange::encode(profile, false, &bytes, &error));
}

void RadioProfileTest::legacyOriginIsConservative()
{
    RadioProfileStore store;
    QVERIFY(store.createProfile("learned-20260101", false));
    QVERIFY(store.save());
    QFile file(QString::fromStdString(RadioProfileStore::storagePath()));
    QVERIFY(file.open(QIODevice::ReadOnly));
    QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
    file.close();
    QJsonArray profiles;
    for (const QJsonValue &value : root.value(QStringLiteral("profiles")).toArray()) {
        QJsonObject entry = value.toObject();
        entry.remove(QStringLiteral("origin"));
        profiles.append(entry);
    }
    root.insert(QStringLiteral("profiles"), profiles);
    root.remove(QStringLiteral("histories"));
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write(QJsonDocument(root).toJson());
    file.close();
    QVERIFY(store.load());
    QCOMPARE(store.activeProfile().origin, RadioProfile::Origin::Learned);
    QVERIFY(store.setActiveProfileName("Default"));
    QCOMPARE(store.activeProfile().origin, RadioProfile::Origin::Unknown);
    std::string bytes;
    std::string error;
    QVERIFY(!RadioProfileExchange::encode(store.activeProfile(), false, &bytes, &error));
    QVERIFY(RadioProfileExchange::encode(store.activeProfile(), true, &bytes, &error));
    QCOMPARE(QJsonDocument::fromJson(QByteArray::fromStdString(bytes)).object().value(QStringLiteral("origin")).toString(), QStringLiteral("learned"));
    QVERIFY(store.save());
    RadioProfileStore restored;
    QVERIFY(restored.load());
    QCOMPARE(restored.activeProfile().origin, RadioProfile::Origin::Unknown);
}

void RadioProfileTest::importPreviewAndReplace()
{
    RadioProfileStore store;
    QVERIFY(store.save());
    RadioProfile imported = store.activeProfile();
    imported.weights.audioWeight = 8.0;
    imported.sessionDecay = {12, 1.0, 0.4, 0.7};
    std::string error;
    QFile file(QString::fromStdString(RadioProfileStore::storagePath()));
    QVERIFY(file.open(QIODevice::ReadOnly));
    const QByteArray before = file.readAll();
    file.close();
    const RadioProfile original = store.activeProfile();
    QVERIFY(store.importProfile(imported, false, true, &error));
    QCOMPARE(store.activeProfile(), original);
    QVERIFY(!store.importProfile(imported, false, false, &error));
    QCOMPARE(store.activeProfile(), original);
    QVERIFY(file.open(QIODevice::ReadOnly));
    QCOMPARE(file.readAll(), before);
    file.close();
    QVERIFY(store.importProfile(imported, true, false, &error));
    QCOMPARE(store.activeProfileName(), original.name);
    QCOMPARE(store.activeProfile().weights.audioWeight, 8.0);
    RadioProfileStore restored;
    QVERIFY(restored.load());
    std::string first;
    std::string second;
    QVERIFY(RadioProfileExchange::encode(imported, false, &first, &error));
    QVERIFY(RadioProfileExchange::encode(restored.activeProfile(), false, &second, &error));
    QCOMPARE(first, second);
    imported.name = "Other";
    QVERIFY(store.importProfile(imported, false, false, &error));
    QCOMPARE(store.activeProfileName(), original.name);
}

void RadioProfileTest::failedImportKeepsMemoryAndStorage()
{
    RadioProfileStore store;
    const RadioProfile original = store.activeProfile();
    const QString storePathQ = QString::fromStdString(RadioProfileStore::storagePath());
    QVERIFY(QDir().mkdir(storePathQ));
    RadioProfile imported = original;
    imported.name = "Other";
    std::string error;
    QStringList warnings;
    auto prevSink = muzaiten::native::setLogSink([&](muzaiten::native::LogLevel level, std::string_view, std::string_view msg) {
        if (level == muzaiten::native::LogLevel::Warn) {
            warnings.push_back(QString::fromUtf8(msg.data(), static_cast<qsizetype>(msg.size())));
        }
    });
    const auto restoreSink = muzaiten::native::makeScopeGuard([&] { muzaiten::native::setLogSink(std::move(prevSink)); });
    QVERIFY(!store.importProfile(imported, false, false, &error));
    QVERIFY(std::ranges::any_of(warnings, [](const QString &w) {
        return w.startsWith(QStringLiteral("Could not save radio profiles: "));
    }));
    QCOMPARE(store.activeProfile(), original);
    QCOMPARE(store.profiles().size(), std::size_t{1});
    QVERIFY(QFileInfo(storePathQ).isDir());
    QVERIFY(QDir().rmdir(storePathQ));
}

void RadioProfileTest::atomicExportAndConsent()
{
    const QString path = m_temp.filePath(QStringLiteral("exchange.json"));
    const std::string pathStd = path.toStdString();
    QFile::remove(path);
    RadioProfile profile = RadioProfileStore::defaultProfile();
    std::string error;
    QVERIFY(RadioProfileExchange::write(pathStd, profile, false, false, &error));
    QFile file(path);
    QVERIFY(file.open(QIODevice::ReadOnly));
    const QByteArray before = file.readAll();
    file.close();
    profile.origin = RadioProfile::Origin::Learned;
    QVERIFY(!RadioProfileExchange::write(pathStd, profile, false, true, &error));
    QVERIFY(!RadioProfileExchange::write(pathStd, profile, true, false, &error));
    QVERIFY(file.open(QIODevice::ReadOnly));
    QCOMPARE(file.readAll(), before);
    file.close();
    QVERIFY(RadioProfileExchange::write(pathStd, profile, true, true, &error));
    RadioProfile read;
    QVERIFY(RadioProfileExchange::read(pathStd, &read, &error));
    QCOMPARE(read.origin, RadioProfile::Origin::Learned);
}

void RadioProfileTest::exportPublishesCompleteFile()
{
    const QString directory = m_temp.filePath(QStringLiteral("publish"));
    QDir().mkpath(directory);
    const QString path = QDir(directory).filePath(QStringLiteral("export.json"));
    const RadioProfile profile = RadioProfileStore::defaultProfile();
    std::string error;
    std::string expected;
    QVERIFY(RadioProfileExchange::encode(profile, false, &expected, &error));
    QVERIFY(RadioProfileExchange::write(path.toStdString(), profile, false, false, &error));
    QCOMPARE(contents(path), QByteArray::fromStdString(expected));
    QCOMPARE(permissionBits(path), referencePermissionBits(m_temp.filePath(QStringLiteral("reference"))));
    QCOMPARE(entries(directory), QStringList{QStringLiteral("export.json")});
}

void RadioProfileTest::exportRefusesExistingSymlink()
{
    const QString directory = m_temp.filePath(QStringLiteral("symlink"));
    QDir().mkpath(directory);
    const QString path = QDir(directory).filePath(QStringLiteral("export.json"));
    const QString target = QDir(directory).filePath(QStringLiteral("target.json"));
    writeFile(target, foreignContent);
    QVERIFY(makeSymlink(target, path));
    std::string error;
    QVERIFY(!RadioProfileExchange::write(path.toStdString(), RadioProfileStore::defaultProfile(), false, false, &error));
    QCOMPARE(error, std::string("Export file already exists. Explicit replace is required."));
    QVERIFY(QFileInfo(path).isSymLink());
    QCOMPARE(contents(target), foreignContent);
}

void RadioProfileTest::exportRefusesDestinationAppearingBeforePublication()
{
    const QString directory = m_temp.filePath(QStringLiteral("late-file"));
    QDir().mkpath(directory);
    const QString path = QDir(directory).filePath(QStringLiteral("export.json"));
    SeamReset reset;
    FilePublish::setBeforePublishHookForTesting([path] { writeFile(path, foreignContent); });
    std::string error;
    QVERIFY(!RadioProfileExchange::write(path.toStdString(), RadioProfileStore::defaultProfile(), false, false, &error));
    QCOMPARE(error, std::string("Export file already exists. Explicit replace is required."));
    QCOMPARE(contents(path), foreignContent);
    QCOMPARE(entries(directory), QStringList{QStringLiteral("export.json")});
}

void RadioProfileTest::exportRefusesSymlinkAppearingBeforePublication()
{
    const QString directory = m_temp.filePath(QStringLiteral("late-symlink"));
    QDir().mkpath(directory);
    const QString path = QDir(directory).filePath(QStringLiteral("export.json"));
    const QString target = QDir(directory).filePath(QStringLiteral("target.json"));
    writeFile(target, foreignContent);
    SeamReset reset;
    FilePublish::setBeforePublishHookForTesting([path, target] { QVERIFY(makeSymlink(target, path)); });
    std::string error;
    QVERIFY(!RadioProfileExchange::write(path.toStdString(), RadioProfileStore::defaultProfile(), false, false, &error));
    QCOMPARE(error, std::string("Export file already exists. Explicit replace is required."));
    QVERIFY(QFileInfo(path).isSymLink());
    QCOMPARE(contents(target), foreignContent);
    QCOMPARE(entries(directory), (QStringList{QStringLiteral("export.json"), QStringLiteral("target.json")}));
}

void RadioProfileTest::exportRefusesDestinationWithoutHardLinks()
{
    const QString directory = m_temp.filePath(QStringLiteral("late-fallback"));
    QDir().mkpath(directory);
    const QString path = QDir(directory).filePath(QStringLiteral("export.json"));
    SeamReset reset;
    FilePublish::setLinkFunctionForTesting(linkWithoutHardLinks);
    FilePublish::setBeforePublishHookForTesting([path] { writeFile(path, foreignContent); });
    std::string error;
    QVERIFY(!RadioProfileExchange::write(path.toStdString(), RadioProfileStore::defaultProfile(), false, false, &error));
    QCOMPARE(error, std::string("Export file already exists. Explicit replace is required."));
    QCOMPARE(contents(path), foreignContent);
    QCOMPARE(entries(directory), QStringList{QStringLiteral("export.json")});
}

void RadioProfileTest::exportReplaceIsExplicitAfterDestinationAppeared()
{
    const QString directory = m_temp.filePath(QStringLiteral("late-replace"));
    QDir().mkpath(directory);
    const QString path = QDir(directory).filePath(QStringLiteral("export.json"));
    const RadioProfile profile = RadioProfileStore::defaultProfile();
    std::string error;
    std::string expected;
    QVERIFY(RadioProfileExchange::encode(profile, false, &expected, &error));
    SeamReset reset;
    FilePublish::setBeforePublishHookForTesting([path] { writeFile(path, foreignContent); });
    QVERIFY(RadioProfileExchange::write(path.toStdString(), profile, false, true, &error));
    QCOMPARE(contents(path), QByteArray::fromStdString(expected));
    QCOMPARE(entries(directory), QStringList{QStringLiteral("export.json")});
}

QTEST_MAIN(RadioProfileTest)
#include "test_radio_profile.moc"
