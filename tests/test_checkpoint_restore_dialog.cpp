#include "app/AppPaths.h"
#include "app/RecoveryFolder.h"
#include "app/StoreGeneration.h"
#include "domain/CheckpointRestore.h"
#include "domain/CoreStore.h"
#include "domain/HistoryStore.h"
#include "domain/ProcessCoordinator.h"
#include "musicdata/DocumentTraversal.h"
#include "musicdata/Framing.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "ui/CheckpointRestoreDialog.h"

#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QInputDialog>
#include <QJsonDocument>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sys/stat.h>
#include <vector>

using namespace Qt::StringLiterals;
using namespace muzaiten::domain;

namespace {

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

void stripRecoveryListener(const std::filesystem::path &srcNamespace, const std::filesystem::path &dstNamespace)
{
    using namespace muzaiten::musicdata;
    std::ifstream manifestIn(srcNamespace / "current.cbor", std::ios::binary);
    QVERIFY(manifestIn.good());
    const Bytes manifestRaw((std::istreambuf_iterator<char>(manifestIn)), std::istreambuf_iterator<char>());
    auto manifest = decodeRecord(manifestRaw, 1024 * 1024);
    auto *manifestEntries = std::get_if<Value::Map>(&manifest.data);
    QVERIFY(manifestEntries != nullptr);
    Value *segmentsVal = nullptr;
    for (auto &[k, v] : *manifestEntries) {
        if (const auto *name = std::get_if<std::string>(&k.data); name && *name == "segments") {
            segmentsVal = &v;
            break;
        }
    }
    auto *segments = segmentsVal ? std::get_if<Value::Array>(&segmentsVal->data) : nullptr;
    QVERIFY(segments && segments->size() == 1);
    const std::string gen(textMember(segments->front(), "generation"));
    QVERIFY(!gen.empty());

    std::filesystem::create_directories(dstNamespace);
    QCOMPARE(::chmod(dstNamespace.c_str(), 0700), 0);

    const auto srcSegment = srcNamespace / (gen + ".mlb");
    const auto dstSegment = dstNamespace / (gen + ".mlb");
    std::ifstream in(srcSegment, std::ios::binary);
    QVERIFY(in.good());
    std::ofstream out(dstSegment, std::ios::binary | std::ios::trunc);
    QVERIFY(out.good());

    struct StripVisitor final : RecordVisitor {
        explicit StripVisitor(std::ostream &stream) : writer(stream, Carrier::Mlb) {}
        FrameWriter writer;
        Sha256 sha;
        Digest digest{};

        void record(Carrier, RecordKind kind, const Value &, ByteView raw) override
        {
            if (kind == RecordKind::Header) {
                auto envelope = decodeRecord(raw);
                auto &body = std::get<Value::Map>(envelope.data).front().second;
                auto &fields = std::get<Value::Map>(body.data);
                for (auto it = fields.begin(); it != fields.end(); ++it) {
                    if (const auto *name = std::get_if<std::string>(&it->first.data); name && *name == "extensions") {
                        auto &ext = std::get<Value::Map>(it->second.data);
                        std::erase_if(ext, [](const auto &entry) {
                            const auto *key = std::get_if<std::string>(&entry.first.data);
                            return key && *key == "org.muzaiten.recovery-listener.v1";
                        });
                        if (ext.empty()) fields.erase(it);
                        break;
                    }
                }
                const auto encoded = encodeRecord(envelope);
                sha.add(encoded);
                writer.writeRecord(encoded);
            } else if (kind == RecordKind::Trailer) {
                digest = sha.finish();
                auto envelope = decodeRecord(raw);
                auto &body = std::get<Value::Map>(envelope.data).front().second;
                setMember(body, "sha256", Value{Bytes(digest.begin(), digest.end())});
                writer.writeRecord(encodeRecord(envelope));
            } else {
                sha.add(raw);
                writer.writeRecord(raw);
            }
        }

        void finish(const Digest &) override { writer.finish(); }
    };

    StripVisitor visitor(out);
    StructureOptions options{};
    options.profile = ValueProfile::Muzaiten;
    (void)traverseDocument(in, options, &visitor);
    out.close();
    QVERIFY(out.good());
    QCOMPARE(::chmod(dstSegment.c_str(), 0600), 0);

    setMember(segments->front(), "sha256", Value{Bytes(visitor.digest.begin(), visitor.digest.end())});
    const auto updatedManifest = encodeRecord(manifest);
    const auto dstManifest = dstNamespace / "current.cbor";
    std::ofstream manifestOut(dstManifest, std::ios::binary | std::ios::trunc);
    manifestOut.write(reinterpret_cast<const char *>(updatedManifest.data()),
        static_cast<std::streamsize>(updatedManifest.size()));
    manifestOut.close();
    QVERIFY(manifestOut.good());
    QCOMPARE(::chmod(dstManifest.c_str(), 0600), 0);
}

} // namespace

class CheckpointRestoreDialogTest final : public QObject {
    Q_OBJECT

private slots:
    void ordinarySplitXdgPreviewActivateAndReopen()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString base = QFileInfo(dir.path()).canonicalFilePath();
        QVERIFY(!base.isEmpty());

        std::vector<std::unique_ptr<ScopedEnv>> overrides;
        for (const auto *name : {"MUZAITEN_STATE_ROOT", "MUZAITEN_DEV_STATE", "MUZAITEN_DATA_DIR",
                                 "MUZAITEN_STATE_DIR", "MUZAITEN_CACHE_DIR", "MUZAITEN_CONFIG_DIR",
                                 "MUZAITEN_STORE_GENERATION"}) {
            overrides.push_back(std::make_unique<ScopedEnv>(name, QByteArray{}));
        }
        for (const auto &[var, sub] : {std::pair{"XDG_DATA_HOME", "/xdg-data"},
                                       {"XDG_STATE_HOME", "/xdg-state"},
                                       {"XDG_CACHE_HOME", "/xdg-cache"},
                                       {"XDG_CONFIG_HOME", "/xdg-config"}}) {
            const auto path = base + QString::fromLatin1(sub);
            QVERIFY(QDir().mkpath(path));
            overrides.push_back(std::make_unique<ScopedEnv>(var, QFile::encodeName(path)));
        }

        const auto profile = AppPaths::ordinaryProfile();
        QVERIFY(profile.root.isEmpty());
        for (const auto &cat : {profile.data, profile.state, profile.cache, profile.config}) {
            QVERIFY(QDir().mkpath(cat));
            QCOMPARE(::chmod(QFile::encodeName(cat).constData(), 0755), 0);
        }

        // Seed root generation g0 directly in the split-XDG ordinary profile, publish a recovery point
        // via RecoveryFolder, then activate g1 so the ordinary installation has a valid selected.cbor.
        const auto g0 = GenerationId::mint();
        const auto g0Path = HistoryPath::checked(profile, g0);
        QVERIFY2(g0Path.has_value(), g0Path ? "" : g0Path.error().detail.c_str());

        const QString recoveryParent = base + u"/external-recovery"_s;
        QVERIFY(QDir().mkpath(recoveryParent));
        QString recoveryDir;
        {
            std::optional<CoreResult<void>> ready;
            auto owner = muzaiten::test::makeProcessCoordinator(*g0Path, DomainOpen::InitializePair,
                [&](CoreResult<void> result) { ready = std::move(result); });
            QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }, 15000));
            QVERIFY2(ready->has_value(), *ready ? "" : ready->error().detail.c_str());

            RecoveryFolder recovery(*owner, profile, nullptr);
            const auto chosenError = recovery.choose(recoveryParent);
            QVERIFY2(chosenError.isEmpty(), qPrintable(chosenError));
            QVERIFY(QTest::qWaitFor([&] { return recovery.status().value(u"current"_s).toBool(); }, 20000));
            recoveryDir = recovery.status().value(u"folder"_s).toString();
            QVERIFY(!recoveryDir.isEmpty());
            const QString g0ChoiceFile = QDir(profile.state).filePath(
                u"recovery-%1.json"_s.arg(QString::fromStdString(g0.text())));
            QVERIFY(QFileInfo::exists(g0ChoiceFile));
        }

        // Discover the published point and activate g0 -> g1 offline on the ordinary profile so selected.cbor exists.
        const auto scan = discoverCheckpoints(StorePaths::absolute(recoveryDir));
        QVERIFY2(scan.has_value(), scan ? "" : scan.error().detail.c_str());
        QCOMPARE(scan->lineages.size(), std::size_t(1));
        QVERIFY(!scan->lineages.front().points.empty());
        const auto &pt = scan->lineages.front().points.front();
        const ActivateCheckpointRestore seedActivate{
            StorePaths::absolute(recoveryDir), {}, pt.manifest.lineage, pt.manifest.segments.back(),
            g0.text(), "dialog-seed-g1", {}, ListenerReconciliation::None, false, {}, profile
        };
        const auto seeded = activateCheckpointRestore(seedActivate);
        QVERIFY2(seeded.has_value(), seeded ? "" : seeded.error().detail.c_str());
        const std::string g1 = seeded->installed.installation;
        QVERIFY(g1 != g0.text());

        // Open the offline desktop restore dialog targeted at the closed split-XDG ordinary profile.
        const auto dialog = CheckpointRestoreDialog::create(profile, recoveryDir);
        auto *choices = dialog->findChild<QComboBox *>(u"checkpointPoints"_s);
        auto *previewTarget = dialog->findChild<QPushButton *>(u"checkpointPreviewTarget"_s);
        auto *details = dialog->findChild<QPlainTextEdit *>(u"checkpointDetails"_s);
        auto *reopen = dialog->findChild<QPushButton *>(u"checkpointReopen"_s);
        QVERIFY(choices && previewTarget && details && reopen);
        QVERIFY(!reopen->isVisible());

        QVERIFY(QTest::qWaitFor([&] { return choices->count() > 0 && previewTarget->isEnabled(); }, 20000));

        // Auto-accept the confirmation QMessageBox when preview finishes and opens it.
        bool confirmedDialog = false;
        QTimer confirmPoller;
        confirmPoller.setInterval(25);
        QObject::connect(&confirmPoller, &QTimer::timeout, dialog.get(), [&] {
            if (confirmedDialog) return;
            for (auto *widget : QApplication::topLevelWidgets()) {
                auto *box = qobject_cast<QMessageBox *>(widget);
                if (!box || box->objectName() != u"checkpointActivateConfirmation"_s || !box->isVisible())
                    continue;
                for (auto *button : box->buttons()) {
                    if (button->text().contains(u"Restore generation"_s)) {
                        confirmedDialog = true;
                        button->click();
                        return;
                    }
                }
            }
        });
        confirmPoller.start();

        previewTarget->click();
        QVERIFY(QTest::qWaitFor([&] {
            return confirmedDialog && details->toPlainText().contains(u"Reopened and selected a writable pair"_s);
        }, 30000));
        confirmPoller.stop();
        QVERIFY(reopen->isEnabled());

        // Verify selected.cbor switched to a new successor g2 and ordinary StoreGeneration opens it cleanly.
        const auto selected = HistoryPath::readSelectedGeneration(profile);
        QVERIFY2(selected.has_value(), selected ? "" : selected.error().detail.c_str());
        const std::string g2 = selected->generation.text();
        QVERIFY(g2 != g0.text() && g2 != g1);
        QCOMPARE(selected->priorGeneration, g1);

        const auto storeSelection = StoreGeneration::select();
        QVERIFY(storeSelection.selectedHistory() != nullptr);
        QCOMPARE(storeSelection.selectedHistory()->corePath().generationId().text(), g2);

        // Verify the successor generation has its own distinct recovery choice file (none yet until chosen).
        const QString g2ChoiceFile = QDir(profile.state).filePath(
            u"recovery-%1.json"_s.arg(QString::fromStdString(g2)));
        QVERIFY(!QFileInfo::exists(g2ChoiceFile));
    }

    void listenerlessPointIdentifiedWithLocalListener()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString base = QFileInfo(dir.path()).canonicalFilePath();
        QVERIFY(!base.isEmpty());

        std::vector<std::unique_ptr<ScopedEnv>> overrides;
        for (const auto *name : {"MUZAITEN_STATE_ROOT", "MUZAITEN_DEV_STATE", "MUZAITEN_DATA_DIR",
                                 "MUZAITEN_STATE_DIR", "MUZAITEN_CACHE_DIR", "MUZAITEN_CONFIG_DIR",
                                 "MUZAITEN_STORE_GENERATION"}) {
            overrides.push_back(std::make_unique<ScopedEnv>(name, QByteArray{}));
        }
        for (const auto &[var, sub] : {std::pair{"XDG_DATA_HOME", "/xdg-data"},
                                       {"XDG_STATE_HOME", "/xdg-state"},
                                       {"XDG_CACHE_HOME", "/xdg-cache"},
                                       {"XDG_CONFIG_HOME", "/xdg-config"}}) {
            const auto path = base + QString::fromLatin1(sub);
            QVERIFY(QDir().mkpath(path));
            overrides.push_back(std::make_unique<ScopedEnv>(var, QFile::encodeName(path)));
        }

        const QString isolatedRoot = base + u"/isolated-target"_s;
        const AppPaths::Profile profile{
            isolatedRoot, isolatedRoot + u"/data"_s, isolatedRoot + u"/state"_s,
            isolatedRoot + u"/cache"_s, isolatedRoot + u"/config"_s
        };
        QCOMPARE(::mkdir(QFile::encodeName(profile.root).constData(), 0700), 0);
        QCOMPARE(::mkdir(QFile::encodeName(profile.state).constData(), 0700), 0);

        const auto g0 = GenerationId::mint();
        const auto g0Path = HistoryPath::checked(profile, g0);
        QVERIFY2(g0Path.has_value(), g0Path ? "" : g0Path.error().detail.c_str());

        const QString recoveryParent = base + u"/source-recovery"_s;
        QVERIFY(QDir().mkpath(recoveryParent));
        QString recoveryDir;
        std::string localListener;
        {
            std::optional<CoreResult<void>> ready;
            auto owner = muzaiten::test::makeProcessCoordinator(*g0Path, DomainOpen::InitializePair,
                [&](CoreResult<void> result) { ready = std::move(result); });
            QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }, 15000));
            QVERIFY2(ready->has_value(), *ready ? "" : ready->error().detail.c_str());

            RecoveryFolder recovery(*owner, profile, nullptr);
            const auto chosenError = recovery.choose(recoveryParent);
            QVERIFY2(chosenError.isEmpty(), qPrintable(chosenError));
            QVERIFY(QTest::qWaitFor([&] { return recovery.status().value(u"current"_s).toBool(); }, 20000));
            recoveryDir = recovery.status().value(u"folder"_s).toString();
            QVERIFY(!recoveryDir.isEmpty());
        }

        {
            const auto srcCore = CoreStore::open(g0Path->corePath());
            QVERIFY2(srcCore.has_value(), srcCore ? "" : srcCore.error().detail.c_str());
            const auto srcMeta = srcCore->installation();
            QVERIFY2(srcMeta.has_value(), srcMeta ? "" : srcMeta.error().detail.c_str());
            localListener = srcMeta->listener;
            QVERIFY(!localListener.empty());
        }

        const auto originalScan = discoverCheckpoints(StorePaths::absolute(recoveryDir));
        QVERIFY2(originalScan.has_value(), originalScan ? "" : originalScan.error().detail.c_str());
        QCOMPARE(originalScan->lineages.size(), std::size_t(1));
        const auto &pt = originalScan->lineages.front().points.front();

        // Activate g0 -> g1 so selected.cbor exists on the target profile.
        const ActivateCheckpointRestore seedActivate{
            StorePaths::absolute(recoveryDir), StorePaths::absolute(isolatedRoot), pt.manifest.lineage,
            pt.manifest.segments.back(), g0.text(), "dialog-listenerless-seed-g1", {},
            ListenerReconciliation::None, false, {}, profile
        };
        const auto seeded = activateCheckpointRestore(seedActivate);
        QVERIFY2(seeded.has_value(), seeded ? "" : seeded.error().detail.c_str());
        const std::string g1 = seeded->installed.installation;

        // Build a listener-less recovery directory by stripping org.muzaiten.recovery-listener.v1.
        const std::filesystem::path listenerlessRoot = StorePaths::absolute(base + u"/listenerless-recovery"_s);
        QCOMPARE(::mkdir(listenerlessRoot.c_str(), 0700), 0);
        const std::string nsName = pt.manifest.lineage.installation + "_" + pt.manifest.lineage.coreOrigin
            + "_" + pt.manifest.lineage.historyOrigin;
        stripRecoveryListener(StorePaths::absolute(recoveryDir) / nsName, listenerlessRoot / nsName);
        if (QTest::currentTestFailed()) return;

        const auto strippedScan = discoverCheckpoints(listenerlessRoot);
        QVERIFY2(strippedScan.has_value(), strippedScan ? "" : strippedScan.error().detail.c_str());
        QCOMPARE(strippedScan->lineages.size(), std::size_t(1));
        QVERIFY(strippedScan->lineages.front().points.front().manifest.localListener.empty());

        const auto dialog = CheckpointRestoreDialog::create(profile, QFile::decodeName(listenerlessRoot.c_str()));
        auto *choices = dialog->findChild<QComboBox *>(u"checkpointPoints"_s);
        auto *previewTarget = dialog->findChild<QPushButton *>(u"checkpointPreviewTarget"_s);
        auto *details = dialog->findChild<QPlainTextEdit *>(u"checkpointDetails"_s);
        auto *reopen = dialog->findChild<QPushButton *>(u"checkpointReopen"_s);
        QVERIFY(choices && previewTarget && details && reopen);

        QVERIFY(QTest::qWaitFor([&] { return choices->count() > 0 && previewTarget->isEnabled(); }, 20000));

        // Drive the full Identify -> Preview -> Restore generation flow for a
        // listener-less recovery point identified with the destination's own listener.
        int stage = 0;
        bool sawRestoreWithoutIdentify = false;
        QTimer driver;
        driver.setInterval(25);
        QObject::connect(&driver, &QTimer::timeout, dialog.get(), [&] {
            if (stage == 0) {
                for (auto *widget : QApplication::topLevelWidgets()) {
                    auto *box = qobject_cast<QMessageBox *>(widget);
                    if (!box || box->objectName() != u"checkpointActivateConfirmation"_s || !box->isVisible())
                        continue;
                    QAbstractButton *identifyBtn = nullptr;
                    for (auto *button : box->buttons()) {
                        if (button->text().contains(u"Restore generation"_s))
                            sawRestoreWithoutIdentify = true;
                        if (button->text().contains(u"Identify recovery listener"_s))
                            identifyBtn = button;
                    }
                    if (identifyBtn) {
                        stage = 1;
                        identifyBtn->click();
                        return;
                    }
                }
            } else if (stage == 1) {
                for (auto *widget : QApplication::topLevelWidgets()) {
                    auto *input = qobject_cast<QInputDialog *>(widget);
                    if (!input || !input->isVisible()) continue;
                    if (auto *edit = input->findChild<QLineEdit *>()) {
                        edit->setText(QString::fromStdString(localListener));
                        stage = 2;
                        input->accept();
                        return;
                    }
                }
            } else if (stage == 2) {
                for (auto *widget : QApplication::topLevelWidgets()) {
                    auto *box = qobject_cast<QMessageBox *>(widget);
                    if (!box || box->objectName() != u"checkpointActivateConfirmation"_s || !box->isVisible())
                        continue;
                    for (auto *button : box->buttons()) {
                        if (button->text().contains(u"Restore generation"_s)) {
                            stage = 3;
                            button->click();
                            return;
                        }
                    }
                }
            }
        });
        driver.start();

        previewTarget->click();
        QVERIFY(QTest::qWaitFor([&] {
            return stage == 3 && details->toPlainText().contains(u"Reopened and selected a writable pair"_s);
        }, 30000));
        driver.stop();
        QVERIFY(!sawRestoreWithoutIdentify);
        QVERIFY(reopen->isEnabled());

        const auto selected = HistoryPath::readSelectedGeneration(profile);
        QVERIFY2(selected.has_value(), selected ? "" : selected.error().detail.c_str());
        QVERIFY(selected->generation.text() != g0.text() && selected->generation.text() != g1);
        QCOMPARE(selected->priorGeneration, g1);
    }
};

QTEST_MAIN(CheckpointRestoreDialogTest)
#include "test_checkpoint_restore_dialog.moc"
