#include "mpd/MpdConfig.h"

#include "native/Fs.h"
#include "native/Utf8.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace {

std::string stripComment(std::string_view line)
{
    bool inQuote = false;
    char quote = '\0';
    for (std::size_t index = 0; index < line.size(); ++index) {
        const char ch = line[index];
        if ((ch == '"' || ch == '\'') && (index == 0 || line[index - 1] != '\\')) {
            if (!inQuote) {
                inQuote = true;
                quote = ch;
            } else if (quote == ch) {
                inQuote = false;
            }
            continue;
        }
        if (ch == '#' && !inQuote) {
            return std::string(line.substr(0, index));
        }
    }
    return std::string(line);
}

void replaceAll(std::string &s, std::string_view from, std::string_view to)
{
    std::size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
}

std::string unquote(std::string_view raw)
{
    std::string value(muzaiten::native::trim(raw));
    if (value.size() >= 2) {
        const char first = value.front();
        const char last = value.back();
        if ((first == '"' && last == '"') || (first == '\'' && last == '\'')) {
            value = value.substr(1, value.size() - 2);
        }
    }
    replaceAll(value, "\\\"", "\"");
    replaceAll(value, "\\'", "'");
    replaceAll(value, "\\\\", "\\");
    return value;
}

void applyValue(MpdConfig *config, std::string_view key, const std::string &value)
{
    if (key == "music_directory") {
        config->musicDirectory = value;
    } else if (key == "playlist_directory") {
        config->playlistDirectory = value;
    } else if (key == "db_file") {
        config->dbFile = value;
    } else if (key == "sticker_file") {
        config->stickerFile = value;
    } else if (key == "metadata_to_use") {
        config->metadataToUse = value;
    }
}

} // namespace

MpdConfig MpdConfigParser::parseText(std::string_view text, std::string_view path)
{
    MpdConfig config;
    config.path = std::string(path);

    std::size_t pos = 0;
    const std::size_t len = text.size();
    while (pos <= len) {
        const std::size_t nl = text.find('\n', pos);
        const std::size_t end = (nl == std::string_view::npos) ? len : nl;
        std::size_t lineLen = end - pos;
        if (lineLen > 0 && text[pos + lineLen - 1] == '\r') {
            --lineLen;
        }
        std::string key;
        std::string value;
        if (parseLine(text.substr(pos, lineLen), &key, &value)) {
            applyValue(&config, key, value);
        }
        if (nl == std::string_view::npos) {
            break;
        }
        pos = nl + 1;
    }

    return config;
}

MpdConfig MpdConfigParser::parseFile(std::string_view path, std::string *error)
{
    const std::filesystem::path fsPath(path);
    const auto contents = muzaiten::native::readFileText(fsPath);
    if (!contents) {
        if (error != nullptr) {
            *error = contents.error();
        }
        MpdConfig config;
        config.path = std::string(path);
        return config;
    }
    return parseText(*contents, path);
}

std::vector<std::string> MpdConfigParser::defaultConfigCandidates()
{
    std::vector<std::string> candidates;
    const auto addUnique = [&candidates](std::string path) {
        if (std::find(candidates.begin(), candidates.end(), path) == candidates.end()) {
            candidates.push_back(std::move(path));
        }
    };
    const std::filesystem::path xdgConfig = muzaiten::native::xdgConfigHome();
    if (!xdgConfig.empty()) {
        addUnique((xdgConfig / "mpd" / "mpd.conf").string());
    }
    if (const char *home = std::getenv("HOME"); home != nullptr && *home != '\0') {
        addUnique((std::filesystem::path(home) / ".config" / "mpd" / "mpd.conf").string());
    }
    addUnique("/etc/mpd.conf");
    return candidates;
}

bool MpdConfigParser::parseLine(std::string_view line, std::string *key, std::string *value)
{
    const std::string stripped = stripComment(line);
    const std::string trimmed(muzaiten::native::trim(stripped));
    if (trimmed.empty() || trimmed.front() == '{' || trimmed.front() == '}') {
        return false;
    }

    std::size_t split = std::string::npos;
    for (std::size_t index = 0; index < trimmed.size(); ++index) {
        if (std::isspace(static_cast<unsigned char>(trimmed[index])) != 0) {
            split = index;
            break;
        }
    }
    if (split == std::string::npos) {
        return false;
    }

    const std::string parsedKey(muzaiten::native::trim(std::string_view(trimmed).substr(0, split)));
    const std::string parsedValue = unquote(std::string_view(trimmed).substr(split + 1));
    if (parsedKey.empty() || parsedValue.empty()) {
        return false;
    }

    *key = parsedKey;
    *value = parsedValue;
    return true;
}
