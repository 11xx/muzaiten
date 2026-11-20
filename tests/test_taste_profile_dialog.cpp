#include "core/MetadataBlob.h"
#include "db/Database.h"
#include "reco/TasteProfile.h"
#include "ui/TasteProfileDialog.h"
#include "app/StoreGeneration.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProcessEnvironment>
#include <QPushButton>
#include <QSignalSpy>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest>

#include <tuple>

class TasteProfileDialogTest final : public QObject {
    Q_OBJECT
private slots:
    void explicitPreviewAndImport();
};

void TasteProfileDialogTest::explicitPreviewAndImport()
{
    const QString evidence = qEnvironmentVariable("MUZAITEN_TASTE_EVIDENCE");
    for (const QString &key : QProcessEnvironment::systemEnvironment().keys()) {
        if (key.startsWith(QLatin1String("MUZAITEN_"))) {
            qunsetenv(key.toUtf8().constData());
        }
    }
    QTemporaryDir temporary(evidence.isEmpty() ? QDir::tempPath() + QStringLiteral("/taste-ui-XXXXXX")
                                               : evidence + QStringLiteral("/gui-XXXXXX"));
    QVERIFY(temporary.isValid());
    temporary.setAutoRemove(evidence.isEmpty());
    qputenv("MUZAITEN_STATE_ROOT", temporary.path().toUtf8());
    QDir().mkpath(temporary.path() + QStringLiteral("/data"));
    const QString libraryPath = temporary.path() + QStringLiteral("/data/library.sqlite");
    {
        Database library(QStringLiteral("taste-ui-library"));
        QVERIFY(library.open(libraryPath));
        // Five library tracks, and a library-disabled root whose genre must
        // stay out of the export.
        for (const auto &[directory, genre, libraryEnabled] : {
                 std::tuple{QStringLiteral("music"), QStringLiteral("Jazz"), true},
                 std::tuple{QStringLiteral("memos"), QStringLiteral("Field recording"), false}}) {
            QVERIFY(QDir(temporary.path()).mkpath(directory));
            ScanRoot root;
            root.path = temporary.filePath(directory);
            root.libraryEnabled = libraryEnabled;
            QVERIFY2(library.saveScanRoot(root), qPrintable(library.lastError()));
            for (int i = 0; i < 5; ++i) {
                Track track;
                track.path = temporary.filePath(QStringLiteral("%1/%2.flac").arg(directory).arg(i));
                track.parentDir = root.path;
                track.filename = QStringLiteral("%1.flac").arg(i);
                track.title = QStringLiteral("title-%1").arg(i);
                track.artistName = QStringLiteral("fixture");
                track.albumArtistName = track.artistName;
                track.albumTitle = QStringLiteral("album-%1").arg(i);
                track.date = QStringLiteral("1987");
                MetadataBlob::FullMetadata metadata;
                metadata.tags.insert(QStringLiteral("GENRE"), {genre});
                const auto encoded = MetadataBlob::encode(metadata);
                track.fullMetadataBlob = encoded.data;
                track.fullMetadataRawSize = encoded.rawSize;
                QVERIFY2(library.upsertTrack(track), qPrintable(library.lastError()));
            }
        }
    }
    const QString connection = QStringLiteral("taste-ui-fixture");
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(libraryPath);
        QVERIFY(db.open());
        QSqlQuery query(db);
        const auto generation = StoreGeneration::select();
        TasteProfileDialog dialog(generation.library(false), generation.features(false));
        QSignalSpy started(&dialog, &TasteProfileDialog::startRequested);
        auto button = [](QWidget *parent, const QString &text) {
            for (auto *candidate : parent->findChildren<QPushButton *>()) {
                if (candidate->text() == text) {
                    return candidate;
                }
            }
            return static_cast<QPushButton *>(nullptr);
        };
        auto *exportButton = button(&dialog, QStringLiteral("Preview library export…"));
        QVERIFY(exportButton != nullptr);
        const QString output = temporary.path() + QStringLiteral("/export.json");
        QByteArray displayed;
        QTimer::singleShot(0, &dialog, [&]() {
            auto *preview = qobject_cast<QDialog *>(QApplication::activeModalWidget());
            QVERIFY(preview != nullptr);
            auto *contents = preview->findChild<QPlainTextEdit *>(QStringLiteral("tastePreviewContents"));
            QVERIFY(contents != nullptr);
            QVERIFY(contents->isReadOnly());
            // The library is read in the background; the preview is up meanwhile.
            QTRY_VERIFY(button(preview, QStringLiteral("Export these contents…"))->isEnabled());
            displayed = contents->toPlainText().toUtf8();
            QVERIFY(!QFile::exists(output));
            preview->reject();
        });
        QTest::ignoreMessage(QtWarningMsg, "This plugin does not support propagateSizeHints()");
        exportButton->click();
        TasteProfile shown;
        QString error;
        QVERIFY2(TasteProfiles::parse(displayed, &shown, &error), qPrintable(error));
        QCOMPARE(shown.genres, (QMap<QString, double>{{QStringLiteral("jazz"), 1.0}}));
        QVERIFY(!QFile::exists(output));
        QTimer::singleShot(0, &dialog, [&]() {
            auto *preview = qobject_cast<QDialog *>(QApplication::activeModalWidget());
            QVERIFY(preview != nullptr);
            auto *contents = preview->findChild<QPlainTextEdit *>(QStringLiteral("tastePreviewContents"));
            QTRY_VERIFY(button(preview, QStringLiteral("Export these contents…"))->isEnabled());
            QCOMPARE(contents->toPlainText().toUtf8(), displayed);
            QVERIFY(query.exec(QStringLiteral("UPDATE track_genres SET genre_folded = 'rock'")));
            // Both variants come from the one reading made when the preview
            // opened: toggling decades never reads the changed library.
            auto *decades = preview->findChild<QCheckBox *>();
            QVERIFY(decades != nullptr && decades->isEnabled());
            decades->setChecked(true);
            TasteProfile withDecades;
            QString parseError;
            QVERIFY2(TasteProfiles::parse(contents->toPlainText().toUtf8(), &withDecades, &parseError),
                     qPrintable(parseError));
            QCOMPARE(withDecades.genres, (QMap<QString, double>{{QStringLiteral("jazz"), 1.0}}));
            QVERIFY(!withDecades.decades.isEmpty());
            decades->setChecked(false);
            QCOMPARE(contents->toPlainText().toUtf8(), displayed);
            QTimer::singleShot(0, &dialog, [&]() {
                auto *destination = qobject_cast<QFileDialog *>(QApplication::activeModalWidget());
                QVERIFY(destination != nullptr);
                destination->setDirectory(temporary.path());
                destination->selectFile(QStringLiteral("export.json"));
                QVERIFY(QMetaObject::invokeMethod(destination, "accept", Qt::DirectConnection));
            });
            button(preview, QStringLiteral("Export these contents…"))->click();
        });
        QTest::ignoreMessage(QtWarningMsg, "This plugin does not support propagateSizeHints()");
        QTest::ignoreMessage(QtWarningMsg, "This plugin does not support propagateSizeHints()");
        exportButton->click();
        QFile file(output);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), displayed);
        file.close();
        QTimer::singleShot(0, &dialog, [&]() {
            auto *source = qobject_cast<QFileDialog *>(QApplication::activeModalWidget());
            QVERIFY(source != nullptr);
            source->setDirectory(temporary.path());
            source->selectFile(QStringLiteral("export.json"));
            QTimer::singleShot(0, &dialog, [&]() {
                auto *preview = qobject_cast<QDialog *>(QApplication::activeModalWidget());
                QVERIFY(preview != nullptr);
                QCOMPARE(preview->findChild<QPlainTextEdit *>(QStringLiteral("tastePreviewContents"))->toPlainText().toUtf8(), displayed);
                QVERIFY(!QFile::exists(TasteProfiles::storagePath()));
                auto *name = preview->findChild<QLineEdit *>();
                QVERIFY(name != nullptr);
                name->setText(QStringLiteral("Synthetic seed"));
                button(preview, QStringLiteral("Import seed"))->click();
            });
            QVERIFY(QMetaObject::invokeMethod(source, "accept", Qt::DirectConnection));
        });
        QTest::ignoreMessage(QtWarningMsg, "This plugin does not support propagateSizeHints()");
        QTest::ignoreMessage(QtWarningMsg, "This plugin does not support propagateSizeHints()");
        button(&dialog, QStringLiteral("Preview import…"))->click();
        QCOMPARE(started.count(), 0);
        QFile seedFile(TasteProfiles::storagePath());
        QVERIFY(seedFile.open(QIODevice::ReadOnly));
        const QByteArray seedBefore = seedFile.readAll();
        seedFile.close();
        QString duplicateError;
        QTimer::singleShot(0, &dialog, [&]() {
            auto *source = qobject_cast<QFileDialog *>(QApplication::activeModalWidget());
            QVERIFY(source != nullptr);
            source->setDirectory(temporary.path());
            source->selectFile(QStringLiteral("export.json"));
            QTimer::singleShot(0, &dialog, [&]() {
                auto *preview = qobject_cast<QDialog *>(QApplication::activeModalWidget());
                QVERIFY(preview != nullptr);
                preview->findChild<QLineEdit *>()->setText(QStringLiteral("Synthetic seed"));
                QTimer::singleShot(0, &dialog, [&]() {
                    auto *message = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
                    QVERIFY(message != nullptr);
                    duplicateError = message->text();
                    QVERIFY(duplicateError.contains(QStringLiteral("Replace an existing seed with this name")));
                    QVERIFY(!duplicateError.contains(QStringLiteral("--replace")));
                    message->accept();
                });
                button(preview, QStringLiteral("Import seed"))->click();
            });
            QVERIFY(QMetaObject::invokeMethod(source, "accept", Qt::DirectConnection));
        });
        QTest::ignoreMessage(QtWarningMsg, "This plugin does not support propagateSizeHints()");
        QTest::ignoreMessage(QtWarningMsg, "This plugin does not support propagateSizeHints()");
        QTest::ignoreMessage(QtWarningMsg, "This plugin does not support propagateSizeHints()");
        button(&dialog, QStringLiteral("Preview import…"))->click();
        QVERIFY(!duplicateError.isEmpty());
        QVERIFY(seedFile.open(QIODevice::ReadOnly));
        QCOMPARE(seedFile.readAll(), seedBefore);
        seedFile.close();
        QCOMPARE(started.count(), 0);
        QFile errorEvidence(temporary.filePath(QStringLiteral("duplicate-import-error.txt")));
        QVERIFY(errorEvidence.open(QIODevice::WriteOnly));
        QCOMPARE(errorEvidence.write(duplicateError.toUtf8()), duplicateError.toUtf8().size());
        auto *seeds = dialog.findChild<QComboBox *>(QStringLiteral("tasteSeeds"));
        QCOMPARE(seeds->currentText(), QStringLiteral("Synthetic seed"));
        button(&dialog, QStringLiteral("Start radio"))->click();
        QCOMPARE(started.count(), 1);
        QCOMPARE(started.at(0).first().toString(), QStringLiteral("Synthetic seed"));
        db.close();
    }
    QSqlDatabase::removeDatabase(connection);
}

int main(int argc, char **argv)
{
    qputenv("QT_STYLE_OVERRIDE", "Fusion");
    qputenv("QT_QPA_PLATFORMTHEME", "");
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication application(argc, argv);
    TasteProfileDialogTest test;
    return QTest::qExec(&test, argc, argv);
}
#include "test_taste_profile_dialog.moc"
