#include "mpd/MpdConfig.h"

#include "native/Fs.h"

#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>

namespace {

QString stripComment(const QString &line)
{
    bool inQuote = false;
    QChar quote;
    for (qsizetype index = 0; index < line.size(); ++index) {
        const QChar ch = line.at(index);
        if ((ch == QLatin1Char('"') || ch == QLatin1Char('\'')) && (index == 0 || line.at(index - 1) != QLatin1Char('\\'))) {
            if (!inQuote) {
                inQuote = true;
                quote = ch;
            } else if (quote == ch) {
                inQuote = false;
            }
            continue;
        }
        if (ch == QLatin1Char('#') && !inQuote) {
            return line.left(index);
        }
    }
    return line;
}

QString unquote(QString value)
{
    value = value.trimmed();
    if (value.size() >= 2) {
        const QChar first = value.front();
        const QChar last = value.back();
        if ((first == QLatin1Char('"') && last == QLatin1Char('"')) || (first == QLatin1Char('\'') && last == QLatin1Char('\''))) {
            value = value.mid(1, value.size() - 2);
        }
    }
    value.replace(QStringLiteral("\\\""), QStringLiteral("\""));
    value.replace(QStringLiteral("\\'"), QStringLiteral("'"));
    value.replace(QStringLiteral("\\\\"), QStringLiteral("\\"));
    return value;
}

void applyValue(MpdConfig *config, const QString &key, const QString &value)
{
    if (key == QStringLiteral("music_directory")) {
        config->musicDirectory = value;
    } else if (key == QStringLiteral("playlist_directory")) {
        config->playlistDirectory = value;
    } else if (key == QStringLiteral("db_file")) {
        config->dbFile = value;
    } else if (key == QStringLiteral("sticker_file")) {
        config->stickerFile = value;
    } else if (key == QStringLiteral("metadata_to_use")) {
        config->metadataToUse = value;
    }
}

} // namespace

MpdConfig MpdConfigParser::parseText(const QString &text, const QString &path)
{
    MpdConfig config;
    config.path = path;

    qsizetype pos = 0;
    const qsizetype len = text.size();
    while (pos <= len) {
        const qsizetype nl = text.indexOf(QLatin1Char('\n'), pos);
        const qsizetype end = (nl < 0) ? len : nl;
        qsizetype lineLen = end - pos;
        if (lineLen > 0 && text.at(pos + lineLen - 1) == QLatin1Char('\r')) {
            --lineLen;
        }
        QString key;
        QString value;
        if (parseLine(text.mid(pos, lineLen), &key, &value)) {
            applyValue(&config, key, value);
        }
        if (nl < 0) {
            break;
        }
        pos = nl + 1;
    }

    return config;
}

MpdConfig MpdConfigParser::parseFile(const QString &path, QString *error)
{
    const QByteArray pathBytes = path.toUtf8();
    const std::filesystem::path fsPath(
        std::string(pathBytes.constData(), static_cast<std::size_t>(pathBytes.size())));
    const auto contents = muzaiten::native::readFileText(fsPath);
    if (!contents) {
        if (error != nullptr) {
            *error = QString::fromUtf8(contents.error().data(),
                                       static_cast<qsizetype>(contents.error().size()));
        }
        MpdConfig config;
        config.path = path;
        return config;
    }

    const QString text = QString::fromUtf8(contents->data(), static_cast<qsizetype>(contents->size()));
    return parseText(text, path);
}

QStringList MpdConfigParser::defaultConfigCandidates()
{
    QStringList candidates;
    const std::filesystem::path xdgConfig = muzaiten::native::xdgConfigHome();
    if (!xdgConfig.empty()) {
        const std::string p = (xdgConfig / "mpd" / "mpd.conf").string();
        candidates.push_back(QString::fromUtf8(p.data(), static_cast<qsizetype>(p.size())));
    }
    if (const char *home = std::getenv("HOME"); home != nullptr && *home != '\0') {
        const std::string p = (std::filesystem::path(home) / ".config" / "mpd" / "mpd.conf").string();
        candidates.push_back(QString::fromUtf8(p.data(), static_cast<qsizetype>(p.size())));
    }
    candidates.push_back(QStringLiteral("/etc/mpd.conf"));
    candidates.removeDuplicates();
    return candidates;
}

bool MpdConfigParser::parseLine(const QString &line, QString *key, QString *value)
{
    const QString trimmed = stripComment(line).trimmed();
    if (trimmed.isEmpty() || trimmed.startsWith(QLatin1Char('{')) || trimmed.startsWith(QLatin1Char('}'))) {
        return false;
    }

    qsizetype split = -1;
    for (qsizetype index = 0; index < trimmed.size(); ++index) {
        if (trimmed.at(index).isSpace()) {
            split = index;
            break;
        }
    }
    if (split < 0) {
        return false;
    }

    const QString parsedKey = trimmed.left(split).trimmed();
    const QString parsedValue = unquote(trimmed.mid(split + 1));
    if (parsedKey.isEmpty() || parsedValue.isEmpty()) {
        return false;
    }

    *key = parsedKey;
    *value = parsedValue;
    return true;
}
