#pragma once

#include "playlist/PlaylistImport.h"

#include <QObject>

#include <memory>

using PlaylistImportCancellation = std::shared_ptr<std::atomic_bool>;

struct PlaylistImportParseResult {
    QVector<PlaylistImport::ImportEntry> entries;
    PlaylistImport::ImportHeader header;
    PlaylistImport::Format format = PlaylistImport::Format::Auto;
    QString error;
};

// Reads files and parses immutable editor snapshots on its owning thread.
class PlaylistParseWorker final : public QObject {
    Q_OBJECT
public:
    using QObject::QObject;

    static constexpr qsizetype maximumBytes = 4 * 1024 * 1024;
    static constexpr qsizetype maximumCharacters = 4 * 1024 * 1024;
    static constexpr qsizetype maximumLines = 25000;
    static constexpr qsizetype maximumEntries = 10000;
    static QString limitError();

    // Parses the file's text as the editor shows it, in the format its extension
    // selects (content detection for other extensions).
    void readFile(quint64 generation, const QString &path,
                  const PlaylistImportCancellation &cancelled);
    // Parses an editor snapshot with content detection.
    void parseText(quint64 generation, const QString &text,
                   const PlaylistImportCancellation &cancelled);

signals:
    void fileRead(quint64 generation, QString text, PlaylistImportParseResult result, QString error);
    void parsed(quint64 generation, PlaylistImportParseResult result);
};

Q_DECLARE_METATYPE(PlaylistImportParseResult)
