#include "domain/CheckpointGenreSettings.h"

#include "core/GenreTags.h"
#include "domain/CoreGraph.h"
#include "domain/CoreSchema.h"
#include "domain/HistoryRecords.h"
#include "domain/PairProtocol.h"
#include "domain/PortableStage.h"
#include "musicdata/TransformRecords.h"
#include "native/Utf8.h"

#include <algorithm>
#include <vector>

namespace muzaiten::domain::detail {
namespace {

using namespace musicdata;

constexpr std::size_t maxEntries = 1024;
constexpr std::size_t maxGenreBytes = 256;

std::string checkedGenre(std::string genre)
{
    if (genre.empty() || genre.find('\0') != std::string::npos || !native::isValidUtf8(genre))
        fail(CoreErrorCode::Rejected, "Genre settings require valid nonempty text");
    if (genre.size() > maxGenreBytes)
        fail(CoreErrorCode::ResourceRefused, "Genre text exceeds its limit");
    return genre;
}

std::string decodeGenre(const Value &value)
{
    const auto raw = asText(value);
    if (raw.size() > maxGenreBytes)
        fail(CoreErrorCode::ResourceRefused, "Genre text exceeds its limit");
    const auto genre = checkedGenre(std::string(raw));
    if (genre != GenreTags::folded(genre))
        fail(CoreErrorCode::Rejected, "Invalid normalized genre settings");
    return genre;
}

const Value::Array &genreList(const Value &body, std::string_view key)
{
    const auto *array = get<Value::Array>(member(body, key));
    if (!array) fail(CoreErrorCode::Rejected, "Genre settings require both lists");
    if (array->size() > maxEntries)
        fail(CoreErrorCode::ResourceRefused, "Genre settings exceed their entry limit");
    return *array;
}

GenreSettings decodeSettings(const Value &body)
{
    const auto *fields = get<Value::Map>(&body);
    if (!fields || fields->size() != 2)
        fail(CoreErrorCode::Rejected, "Invalid checkpoint genre settings");
    GenreSettings settings;
    std::string previous;
    for (const auto &entry : genreList(body, "aliases")) {
        const auto &pair = items(&entry);
        if (pair.size() != 2) fail(CoreErrorCode::Rejected, "Invalid genre alias entry");
        const auto alias = decodeGenre(pair[0]);
        const auto canonical = decodeGenre(pair[1]);
        if (alias <= previous || alias == canonical)
            fail(CoreErrorCode::Rejected, "Invalid genre alias ordering or target");
        settings.aliases.emplace(alias, canonical);
        previous = alias;
    }
    previous.clear();
    for (const auto &entry : genreList(body, "ignored")) {
        const auto genre = decodeGenre(entry);
        if (genre <= previous) fail(CoreErrorCode::Rejected, "Invalid ignored genre ordering");
        settings.ignored.insert(genre);
        previous = genre;
    }
    return settings;
}

Value encodeSettings(const GenreSettings &settings)
{
    if (settings.aliases.size() > maxEntries || settings.ignored.size() > maxEntries)
        fail(CoreErrorCode::ResourceRefused, "Genre settings exceed their entry limit");
    std::vector<std::string> aliasKeys;
    aliasKeys.reserve(settings.aliases.size());
    for (const auto &[k, v] : settings.aliases) {
        (void)v;
        aliasKeys.push_back(k);
    }
    std::vector<std::string> ignoredKeys(settings.ignored.begin(), settings.ignored.end());
    std::ranges::sort(aliasKeys);
    std::ranges::sort(ignoredKeys);
    Value::Array aliases, ignored;
    for (const auto &alias : aliasKeys) {
        Value::Array pair;
        pair.push_back(stringValue(alias));
        pair.push_back(stringValue(settings.aliases.at(alias)));
        aliases.push_back(Value{std::move(pair)});
    }
    for (const auto &genre : ignoredKeys) ignored.push_back(stringValue(genre));
    auto data = object();
    setMember(data, "aliases", Value{std::move(aliases)});
    setMember(data, "ignored", Value{std::move(ignored)});
    return data;
}

void save(const Database &db, const Value &body)
{
    const auto bytes = encodeRecord(body);
    write(db, R"(INSERT INTO ops_genre_settings VALUES(1,?1)
        ON CONFLICT(singleton) DO UPDATE SET body=excluded.body)", ByteView(bytes));
}

std::string apply(GenreSettings &settings, const EditGenreAlias &edit)
{
    const auto alias = checkedGenre(GenreTags::folded(edit.alias));
    if (!edit.canonical) {
        settings.aliases.erase(alias);
        return alias;
    }
    const auto canonical = checkedGenre(GenreTags::folded(*edit.canonical));
    if (alias == canonical) fail(CoreErrorCode::Rejected, "Genre alias must point at a different canonical genre");
    if (!edit.previousAlias.empty()) settings.aliases.erase(checkedGenre(GenreTags::folded(edit.previousAlias)));
    settings.aliases[alias] = canonical;
    return alias;
}

std::string apply(GenreSettings &settings, const EditIgnoredRadioGenre &edit)
{
    auto genre = checkedGenre(GenreTags::folded(edit.genre));
    if (edit.resolveAlias) genre = GenreTags::canonical(genre, settings.aliases);
    if (edit.ignored) settings.ignored.insert(genre);
    else settings.ignored.erase(genre);
    return genre;
}

}

std::optional<GenreSettings> readGenreSettings(const Database &db)
{
    Query row(db, "SELECT body FROM ops_genre_settings WHERE singleton=1");
    if (!row.next()) return std::nullopt;
    const auto bytes = row.bytes(0);
    if (bytes.size() > CatalogueBatch::maxRecordBytes)
        fail(CoreErrorCode::ResourceRefused, "Genre settings exceed their storage limit");
    return decodeSettings(decodeRecord(bytes));
}

void boundGenreSettingsEdit(const GenreSettingsEdit &edit)
{
    const auto bounded = [](const std::string &text) {
        if (text.size() > maxGenreBytes)
            fail(CoreErrorCode::ResourceRefused, "Genre text exceeds its limit");
    };
    if (const auto *alias = std::get_if<EditGenreAlias>(&edit)) {
        bounded(alias->alias);
        bounded(alias->previousAlias);
        if (alias->canonical) bounded(*alias->canonical);
    } else {
        bounded(std::get<EditIgnoredRadioGenre>(edit).genre);
    }
}

std::string editGenreSettings(const Database &db, const GenreSettingsEdit &edit)
{
    const auto before = readGenreSettings(db).value_or(GenreSettings{});
    auto after = before;
    auto term = std::visit([&](const auto &change) { return apply(after, change); }, edit);
    if (before != after) {
        save(db, encodeSettings(after));
        commitFrontier(db, true);
        recordStamp(db);
    }
    return term;
}

std::optional<Value> checkpointGenreSettings(const Database &db)
{
    const auto settings = readGenreSettings(db);
    if (!settings) return std::nullopt;
    auto extension = object();
    setMember(extension, "kind", stringValue(checkpointGenreSettingsKind));
    setMember(extension, "class", stringValue("private"));
    setMember(extension, "value", encodeSettings(*settings));
    return extension;
}

GenreSettings decodeCheckpointGenreSettings(const Value &ext)
{
    const auto *body = member(ext, "value");
    if (!body || member(ext, "id") || !items(member(ext, "about")).empty()
        || textMember(ext, "class") != "private")
        fail(CoreErrorCode::Rejected, "Invalid checkpoint genre settings extension");
    return decodeSettings(*body);
}

GenreRecoveryChoice selectCheckpointGenreSettings(const PortableStage &stage, const Database *prior,
    const std::function<bool()> &cancelled)
{
    Query rows(stage.rows(), "SELECT body,segment FROM incoming WHERE kind=?1 ORDER BY position", RowId(RecordKind::Ext));
    std::optional<GenreSettings> latest;
    std::optional<RowId> segment;
    while (rows.next()) {
        checkCancelled(cancelled);
        const auto ext = decodeRecord(rows.bytes(0));
        if (textMember(ext, "kind") != checkpointGenreSettingsKind) continue;
        if (segment == rows.integer(1))
            fail(CoreErrorCode::Rejected, "Invalid checkpoint genre settings extension");
        latest = decodeCheckpointGenreSettings(ext);
        segment = rows.integer(1);
    }
    std::optional<GenreSettings> local;
    if (prior && pragma(*prior, "PRAGMA user_version") >= genreSettingsSchemaVersion)
        local = readGenreSettings(*prior);
    if (latest) {
        const auto disposition = local && *latest != *local
            ? RestoreGenreCuration::ReplacePrior : RestoreGenreCuration::UseCheckpoint;
        return {disposition, std::move(latest)};
    }
    if (local) return {RestoreGenreCuration::KeepPrior, std::move(local)};
    return {RestoreGenreCuration::Uncaptured, std::nullopt};
}

void installCheckpointGenreSettings(const Database &db, const GenreRecoveryChoice &choice)
{
    if (choice.settings) save(db, encodeSettings(*choice.settings));
}

}
