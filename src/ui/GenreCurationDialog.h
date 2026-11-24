#pragma once

#include "reco/GenreCuration.h"

#include <QDialog>

class CoreClient;
class LibraryReader;
class LibraryWriter;
class QLineEdit;
class QListWidget;
class QTableWidget;

class GenreCurationDialog final : public QDialog {
    Q_OBJECT

public:
    GenreCurationDialog(LibraryReader *reader, LibraryWriter *writer, CoreClient *core, QWidget *parent = nullptr);

private:
    void refreshAliases();
    void refreshIgnored();
    void refreshVocabulary();
    void addAlias();
    void editAlias();
    void removeAlias();
    void addIgnoredGenre();
    void removeIgnoredGenre();
    void setAlias(const QString &alias, const QString &canonical);
    void showError(const QString &message);

    void reload();
    void mutate(muzaiten::domain::GenreSettingsEdit edit);
    CoreClient *m_core;
    LibraryReader *m_reader = nullptr;
    LibraryWriter *m_writer = nullptr;
    quint64 m_revision = 0;
    QHash<QString, QString> m_aliasValues;
    QStringList m_ignoredValues;
    QTableWidget *m_aliases = nullptr;
    QListWidget *m_ignored = nullptr;
    QLineEdit *m_vocabularyFilter = nullptr;
    QTableWidget *m_vocabulary = nullptr;
    QVector<GenreCuration::ReportRow> m_vocabularyRows;
};
