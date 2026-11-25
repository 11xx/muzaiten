#include "app/AppPaths.h"
#include "ui/LegacyAdoptionDialog.h"

#include <QDialog>
#include <QDir>
#include <QFile>
#include <QLabel>
#include <QPushButton>
#include <QTemporaryDir>
#include <QTest>

#include <memory>
#include <optional>
#include <sys/stat.h>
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
        if (isolated) {
            profile = {dir.path(), dir.path() + u"/data"_s, dir.path() + u"/state"_s,
                       dir.path() + u"/cache"_s, dir.path() + u"/config"_s};
        } else {
            for (const auto *name : {"MUZAITEN_STATE_ROOT", "MUZAITEN_DEV_STATE", "MUZAITEN_DATA_DIR",
                                     "MUZAITEN_STATE_DIR", "MUZAITEN_CACHE_DIR", "MUZAITEN_CONFIG_DIR"}) {
                overrides.push_back(std::make_unique<ScopedEnv>(name, QByteArray{}));
            }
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
        const auto generations = profile.data + u"/generations"_s;
        const auto receipt = generations + u"/.legacy-adoption.json"_s;
        const auto rollback = generations + u"/.legacy-rollback.cbor"_s;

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
            writePrivateFile(receipt, R"({"schema":"muzaiten-legacy-preparation/2"})");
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

        // Once rolled back, Open library becomes available again.
        writePrivateFile(rollback, "rollback-marker");
        {
            const auto dialog = LegacyAdoptionDialog::create(profile);
            auto *reopen = dialog->findChild<QPushButton *>(u"legacyReopen"_s);
            auto *status = dialog->findChild<QLabel *>(u"legacyAdoptionStatus"_s);
            QVERIFY(reopen && status);
            QVERIFY(reopen->isEnabled());
            QCOMPARE(status->text(), u"Legacy library selected"_s);
        }
    }
};

QTEST_MAIN(LegacyAdoptionDialogTest)
#include "test_legacy_adoption_dialog.moc"
