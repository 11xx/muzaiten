#include "playlist/PlaylistParseWorker.h"

#include <QFile>
#include <QTextDocument>

namespace {

bool exceedsTextLimit(const QString &text)
{
    return text.size() > PlaylistParseWorker::maximumCharacters
        || text.count(QLatin1Char('\n')) >= PlaylistParseWorker::maximumLines;
}

PlaylistImportParseResult parseSnapshot(const QString &text, PlaylistImport::Format format,
                                        const PlaylistImportCancellation &cancelled)
{
    PlaylistImportParseResult result;
    if (exceedsTextLimit(text)) {
        result.error = PlaylistParseWorker::limitError();
        return result;
    }
    result.format = format == PlaylistImport::Format::Auto ? PlaylistImport::detectFormat(text)
                                                           : format;
    result.entries = PlaylistImport::parse(text, result.format, &result.header, cancelled.get());
    if (result.entries.size() > PlaylistParseWorker::maximumEntries) {
        result = {};
        result.error = PlaylistParseWorker::limitError();
    }
    return result;
}

} // namespace

QString PlaylistParseWorker::limitError()
{
    return QStringLiteral("Playlist is too large: split it into files of at most 4 MiB, "
                          "25,000 text lines and 10,000 entries.");
}

void PlaylistParseWorker::readFile(quint64 generation, const QString &path,
                                   const PlaylistImportCancellation &cancelled)
{
    if (cancelled->load(std::memory_order_relaxed)) {
        return;
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        emit fileRead(generation, {}, {}, file.errorString());
        return;
    }
    if (file.size() > maximumBytes) {
        emit fileRead(generation, {}, {}, limitError());
        return;
    }
    QByteArray bytes;
    while (!file.atEnd()) {
        if (cancelled->load(std::memory_order_relaxed)) {
            return;
        }
        const QByteArray chunk = file.read(64 * 1024);
        if (file.error() != QFileDevice::NoError) {
            emit fileRead(generation, {}, {}, file.errorString());
            return;
        }
        bytes += chunk;
        if (bytes.size() > maximumBytes) {
            emit fileRead(generation, {}, {}, limitError());
            return;
        }
    }
    if (!cancelled->load(std::memory_order_relaxed)) {
        const QString text = QString::fromUtf8(bytes);
        bytes.clear();
        if (exceedsTextLimit(text)) {
            emit fileRead(generation, {}, {}, limitError());
            return;
        }
        QString editorText;
        {
            // QTextDocument applies the same plain-text normalization as the editor.
            QTextDocument document;
            document.setPlainText(text);
            editorText = document.toPlainText();
        }
        auto result = parseSnapshot(editorText, PlaylistImport::formatForPath(path), cancelled);
        if (!cancelled->load(std::memory_order_relaxed)) {
            const QString error = result.error;
            emit fileRead(generation, text, std::move(result), error);
        }
    }
}

void PlaylistParseWorker::parseText(quint64 generation, const QString &text,
                                    const PlaylistImportCancellation &cancelled)
{
    if (cancelled->load(std::memory_order_relaxed)) {
        return;
    }
    auto result = parseSnapshot(text, PlaylistImport::Format::Auto, cancelled);
    if (!cancelled->load(std::memory_order_relaxed)) {
        emit parsed(generation, std::move(result));
    }
}
