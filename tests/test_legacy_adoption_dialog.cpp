#include "app/AppPaths.h"
#include "app/StoreGeneration.h"
#include "domain/HistoryStore.h"
#include "musicdata/Cbor.h"
#include "ui/LegacyAdoptionDialog.h"

#include <QCryptographicHash>
#include <QDialog>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QPushButton>
#include <QTemporaryDir>
#include <QTest>

#include <memory>
#include <optional>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <utility>
#include <vector>

using namespace Qt::StringLiterals;

namespace {

void writePrivateFile(const QString &path, const QByteArray &content)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    ::chmod(QFile::encodeName(QFileInfo(path).absolutePath()).constData(), 0700);
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QCOMPARE(file.write(content), content.size());
    file.close();
    QCOMPARE(::chmod(QFile::encodeName(path).constData(), 0600), 0);
}

QByteArray readAllBytes(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    return file.readAll();
}

QString directoryIdentity(const QString &path)
{
    QDir().mkpath(path);
    ::chmod(QFile::encodeName(path).constData(), 0700);
    struct stat info{};
    if (::lstat(QFile::encodeName(path).constData(), &info) != 0) return {};
    return QStringLiteral("%1:%2").arg(qulonglong(info.st_dev)).arg(qulonglong(info.st_ino));
}

QByteArray encodeSelectionRecord(const std::string &generation, const std::string &operation)
{
    using namespace muzaiten::musicdata;
    Value::Map entries;
    entries.emplace_back(Value{std::string("version")}, Value{std::uint64_t(1)});
    entries.emplace_back(Value{std::string("generation")}, Value{generation});
    entries.emplace_back(Value{std::string("operation")}, Value{operation});
    const auto raw = encodeRecord(Value{std::move(entries)});
    return QByteArray(reinterpret_cast<const char *>(raw.data()), static_cast<qsizetype>(raw.size()));
}

struct ScopedEnv {
    QByteArray key;
    std::optional<QByteArray> previous;
    ScopedEnv(const char *name, const QByteArray &value)
        : key(name), previous(qEnvironmentVariableIsSet(name) ? std::optional(qgetenv(name)) : std::nullopt)
    {
        if (value.isNull()) qunsetenv(name);
        else qputenv(name, value);
    }
    ~ScopedEnv()
    {
        if (previous) qputenv(key.constData(), *previous);
        else qunsetenv(key.constData());
    }
};

} // namespace

class LegacyAdoptionDialogTest final : public QObject {
    Q_OBJECT

private slots:
    void interruptedAdoptionDisablesAndRefusesOpenLibrary_data()
    {
        QTest::addColumn<bool>("isolated");
        QTest::newRow("isolated") << true;
        QTest::newRow("ordinary") << false;
    }

    void interruptedAdoptionDisablesAndRefusesOpenLibrary()
    {
        QFETCH(bool, isolated);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        std::vector<std::unique_ptr<ScopedEnv>> overrides;
        AppPaths::Profile profile;
        QString sourceIdentity;
        for (const auto *name : {"MUZAITEN_STATE_ROOT", "MUZAITEN_DEV_STATE", "MUZAITEN_DATA_DIR",
                                 "MUZAITEN_STATE_DIR", "MUZAITEN_CACHE_DIR", "MUZAITEN_CONFIG_DIR",
                                 "MUZAITEN_STORE_GENERATION"}) {
            overrides.push_back(std::make_unique<ScopedEnv>(name, QByteArray{}));
        }
        if (isolated) {
            overrides.push_back(std::make_unique<ScopedEnv>("MUZAITEN_STATE_ROOT", QFile::encodeName(dir.path())));
            profile = AppPaths::resolveProfile();
            QVERIFY(!profile.root.isEmpty());
            for (const auto &sub : {profile.data, profile.state, profile.cache, profile.config}) {
                QVERIFY(QDir().mkpath(sub));
                QCOMPARE(::chmod(QFile::encodeName(sub).constData(), 0700), 0);
            }
        } else {
            for (const auto &[var, sub] : {std::pair{"XDG_DATA_HOME", "/xdg-data"},
                                           {"XDG_STATE_HOME", "/xdg-state"},
                                           {"XDG_CACHE_HOME", "/xdg-cache"},
                                           {"XDG_CONFIG_HOME", "/xdg-config"}}) {
                const auto base = dir.path() + QString::fromLatin1(sub);
                QVERIFY(QDir().mkpath(base));
                overrides.push_back(std::make_unique<ScopedEnv>(var, QFile::encodeName(base)));
            }
            profile = AppPaths::ordinaryProfile();
            QVERIFY(profile.root.isEmpty());
        }
        for (const auto &file : {profile.data + u"/library.sqlite"_s, profile.data + u"/playlists.sqlite"_s,
                                 profile.data + u"/history.sqlite"_s, profile.state + u"/state.sqlite"_s}) {
            writePrivateFile(file, "legacy-store-fixture");
        }
        sourceIdentity = StoreGeneration::select().legacySourceIdentity();
        QCOMPARE(sourceIdentity.size(), 64);
        const auto generations = profile.data + u"/generations"_s;
        const auto receipt = generations + u"/.legacy-adoption.json"_s;
        const auto selected = generations + u"/selected.cbor"_s;
        const auto rollback = generations + u"/.legacy-rollback.cbor"_s;
        const auto anchor = muzaiten::domain::GenerationId::mint().text();
        const auto anchorText = QString::fromStdString(anchor);
        const std::string operation = "dialog-cutover";
        const auto generationIdentity = directoryIdentity(generations + u'/' + anchorText);
        QVERIFY(!generationIdentity.isEmpty());
        const QByteArray validReceipt = QJsonDocument(QJsonObject{
            {u"schema"_s, u"muzaiten-legacy-preparation/2"_s},
            {u"prior_selector"_s, u"legacy"_s},
            {u"generation"_s, anchorText},
            {u"generation_identity"_s, generationIdentity},
            {u"input"_s, QJsonObject{
                {u"operation"_s, QString::fromStdString(operation)},
                {u"home"_s, profile.installationPath()},
                {u"source_identity"_s, sourceIdentity},
            }},
        }).toJson(QJsonDocument::Compact);

        // Clean legacy profile allows opening the library.
        {
            const auto dialog = LegacyAdoptionDialog::create(profile);
            auto *reopen = dialog->findChild<QPushButton *>(u"legacyReopen"_s);
            auto *status = dialog->findChild<QLabel *>(u"legacyAdoptionStatus"_s);
            QVERIFY(reopen && status);
            QVERIFY(reopen->isEnabled());
            QCOMPARE(status->text(), u"Legacy library selected"_s);

            // If adoption becomes interrupted while the dialog is open, clicking
            // Open library must refuse without closing or launching.
            writePrivateFile(receipt, validReceipt);
            reopen->click();
            QCOMPARE(dialog->result(), 0);
            QVERIFY(!reopen->isEnabled());
            QCOMPARE(status->text(), u"Finish the interrupted legacy adoption before opening the library."_s);
            QVERIFY(!status->text().contains(QChar(0x2014)));
        }

        // Opening the dialog directly in the interrupted state starts with Open library disabled.
        {
            const auto dialog = LegacyAdoptionDialog::create(profile);
            auto *reopen = dialog->findChild<QPushButton *>(u"legacyReopen"_s);
            auto *status = dialog->findChild<QLabel *>(u"legacyAdoptionStatus"_s);
            QVERIFY(reopen && status);
            QVERIFY(!reopen->isEnabled());
            QCOMPARE(status->text(), u"Finish the interrupted legacy adoption before opening the library."_s);
            QVERIFY(!status->text().contains(QChar(0x2014)));
        }

        // Malformed or mismatched rollback receipts must keep Open library disabled
        // and preserve the original file bytes on disk.
        const std::vector<QByteArray> invalidRollbacks = {
            QByteArray{},
            QByteArray("rollback-marker"),
            encodeSelectionRecord(anchor, "other-operation"),
            encodeSelectionRecord(muzaiten::domain::GenerationId::mint().text(), operation),
        };
        for (const auto &bad : invalidRollbacks) {
            writePrivateFile(rollback, bad);
            const auto dialog = LegacyAdoptionDialog::create(profile);
            auto *reopen = dialog->findChild<QPushButton *>(u"legacyReopen"_s);
            auto *status = dialog->findChild<QLabel *>(u"legacyAdoptionStatus"_s);
            QVERIFY(reopen && status);
            QVERIFY(!reopen->isEnabled());
            QCOMPARE(status->text(), u"Cannot read the selected generation."_s);
            QCOMPARE(readAllBytes(rollback), bad);
        }
        QVERIFY(QFile::remove(rollback));

        // Corrupt selected.cbor must also keep Open library disabled and remain untouched.
        const QByteArray corruptSelected("not-cbor");
        writePrivateFile(selected, corruptSelected);
        {
            const auto dialog = LegacyAdoptionDialog::create(profile);
            auto *reopen = dialog->findChild<QPushButton *>(u"legacyReopen"_s);
            auto *status = dialog->findChild<QLabel *>(u"legacyAdoptionStatus"_s);
            QVERIFY(reopen && status);
            QVERIFY(!reopen->isEnabled());
            QCOMPARE(status->text(), u"Cannot read the selected generation."_s);
            QCOMPARE(readAllBytes(selected), corruptSelected);
        }
        QVERIFY(QFile::remove(selected));

        // Once a valid rollback receipt matching the adoption is present, Open library becomes available again.
        writePrivateFile(rollback, encodeSelectionRecord(anchor, operation));
        QVERIFY(muzaiten::domain::HistoryPath::readLegacyRollback(profile).has_value());
        {
            const auto dialog = LegacyAdoptionDialog::create(profile);
            auto *reopen = dialog->findChild<QPushButton *>(u"legacyReopen"_s);
            auto *status = dialog->findChild<QLabel *>(u"legacyAdoptionStatus"_s);
            QVERIFY(reopen && status);
            QVERIFY(reopen->isEnabled());
            QCOMPARE(status->text(), u"Legacy library selected"_s);
        }

        // Legacy <st_dev>:<st_ino> receipts written on anonymous filesystems (major == 0,
        // such as Btrfs subvolumes) must survive a reboot that assigns a different anonymous
        // st_dev while preserving the exact inodes, and still refuse wrong inodes.
        struct stat anchorInfo{};
        QCOMPARE(::lstat(QFile::encodeName(generations + u'/' + anchorText).constData(), &anchorInfo), 0);
        if (major(anchorInfo.st_dev) == 0) {
            const qulonglong shiftedDev = qulonglong(anchorInfo.st_dev) == 35ULL ? 47ULL : 35ULL;
            QCryptographicHash legacyHash(QCryptographicHash::Sha256);
            for (const auto &file : {profile.data + u"/library.sqlite"_s, profile.data + u"/playlists.sqlite"_s,
                                     profile.data + u"/history.sqlite"_s, profile.state + u"/state.sqlite"_s}) {
                struct stat st{};
                const auto native = QFile::encodeName(file);
                QCOMPARE(::lstat(native.constData(), &st), 0);
                legacyHash.addData(native);
                legacyHash.addData(QByteArrayView("\0", 1));
                legacyHash.addData(QByteArray::number(shiftedDev) + ':' + QByteArray::number(qulonglong(st.st_ino)));
                legacyHash.addData(QByteArrayView("\0", 1));
            }
            const QByteArray btrfsRebootReceipt = QJsonDocument(QJsonObject{
                {u"schema"_s, u"muzaiten-legacy-preparation/2"_s},
                {u"prior_selector"_s, u"legacy"_s},
                {u"generation"_s, anchorText},
                {u"generation_identity"_s, QStringLiteral("%1:%2").arg(shiftedDev).arg(qulonglong(anchorInfo.st_ino))},
                {u"input"_s, QJsonObject{
                    {u"operation"_s, QString::fromStdString(operation)},
                    {u"home"_s, profile.installationPath()},
                    {u"source_identity"_s, QString::fromLatin1(legacyHash.result().toHex())},
                }},
            }).toJson(QJsonDocument::Compact);
            writePrivateFile(receipt, btrfsRebootReceipt);
            {
                const auto dialog = LegacyAdoptionDialog::create(profile);
                auto *reopen = dialog->findChild<QPushButton *>(u"legacyReopen"_s);
                auto *status = dialog->findChild<QLabel *>(u"legacyAdoptionStatus"_s);
                QVERIFY(reopen && status);
                QVERIFY(reopen->isEnabled());
                QCOMPARE(status->text(), u"Legacy library selected"_s);
            }
            const QByteArray wrongInodeReceipt = QJsonDocument(QJsonObject{
                {u"schema"_s, u"muzaiten-legacy-preparation/2"_s},
                {u"prior_selector"_s, u"legacy"_s},
                {u"generation"_s, anchorText},
                {u"generation_identity"_s, QStringLiteral("%1:%2").arg(shiftedDev).arg(qulonglong(anchorInfo.st_ino) + 1ULL)},
                {u"input"_s, QJsonObject{
                    {u"operation"_s, QString::fromStdString(operation)},
                    {u"home"_s, profile.installationPath()},
                    {u"source_identity"_s, QString::fromLatin1(legacyHash.result().toHex())},
                }},
            }).toJson(QJsonDocument::Compact);
            writePrivateFile(receipt, wrongInodeReceipt);
            {
                const auto dialog = LegacyAdoptionDialog::create(profile);
                auto *reopen = dialog->findChild<QPushButton *>(u"legacyReopen"_s);
                auto *status = dialog->findChild<QLabel *>(u"legacyAdoptionStatus"_s);
                QVERIFY(reopen && status);
                QVERIFY(!reopen->isEnabled());
                QCOMPARE(status->text(), u"Cannot read the selected generation."_s);
            }
        }

        // Tampering input.source_identity in .legacy-adoption.json must disable Open library
        // on both isolated and ordinary profiles and leave the receipt untouched.
        const QString wrongSource = QString(64, sourceIdentity.startsWith(u'0') ? u'1' : u'0');
        const QByteArray tamperedReceipt = QJsonDocument(QJsonObject{
            {u"schema"_s, u"muzaiten-legacy-preparation/2"_s},
            {u"prior_selector"_s, u"legacy"_s},
            {u"generation"_s, anchorText},
            {u"generation_identity"_s, generationIdentity},
            {u"input"_s, QJsonObject{
                {u"operation"_s, QString::fromStdString(operation)},
                {u"home"_s, profile.installationPath()},
                {u"source_identity"_s, wrongSource},
            }},
        }).toJson(QJsonDocument::Compact);
        writePrivateFile(receipt, tamperedReceipt);
        {
            const auto dialog = LegacyAdoptionDialog::create(profile);
            auto *reopen = dialog->findChild<QPushButton *>(u"legacyReopen"_s);
            auto *status = dialog->findChild<QLabel *>(u"legacyAdoptionStatus"_s);
            QVERIFY(reopen && status);
            QVERIFY(!reopen->isEnabled());
            QCOMPARE(status->text(), u"Cannot read the selected generation."_s);
            QCOMPARE(readAllBytes(receipt), tamperedReceipt);
        }
    }
};

QTEST_MAIN(LegacyAdoptionDialogTest)
#include "test_legacy_adoption_dialog.moc"
