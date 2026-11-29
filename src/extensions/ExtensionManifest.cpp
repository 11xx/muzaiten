#include "extensions/ExtensionManifest.h"
#include "extensions/ExtensionArtwork.h"
#include "extensions/ExtensionCatalogueWire.h"
#include "extensions/ExtensionSecrets.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>
#include <QStringDecoder>
#include <algorithm>

namespace ExtensionManifestReader {
ExtensionManifest read(const QString &path)
{
    ExtensionManifest result;
    result.path = QFileInfo(path).absoluteFilePath();
    result.status.id = QFileInfo(path).fileName().chopped(QStringLiteral(".extension.json").size());
    result.status.name = result.status.id;
    result.status.state = ExtensionStatus::State::Refused;
    auto fail = [&](const QString &message) {
        result.status.message = message;
        result.status.lastError = message;
        return result;
    };
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() > 1024 * 1024)
        return fail(QStringLiteral("Cannot read extension manifest within size limit"));
    const QByteArray bytes = file.readAll();
    QStringDecoder decoder(QStringDecoder::Utf8, QStringConverter::Flag::Stateless);
    [[maybe_unused]] const QString decoded = decoder.decode(bytes);
    if (decoder.hasError()) return fail(QStringLiteral("Invalid extension manifest UTF-8"));
    QJsonParseError parse;
    const auto document = QJsonDocument::fromJson(bytes, &parse);
    if (parse.error != QJsonParseError::NoError || !document.isObject())
        return fail(QStringLiteral("Invalid extension manifest JSON"));
    const auto object = document.object();
    const QString id = object.value(QStringLiteral("id")).toString();
    static const QRegularExpression idPattern(QStringLiteral("\\A[a-z0-9][a-z0-9.-]{0,63}\\z"));
    if (!idPattern.match(id).hasMatch()) return fail(QStringLiteral("Invalid extension identifier"));
    result.status.id = id;
    if (object.value(QStringLiteral("manifest_version")) != QJsonValue(1)
        || !object.value(QStringLiteral("protocol_versions")).toArray().contains(1))
        return fail(QStringLiteral("Unsupported extension manifest or protocol version"));
    for (const auto &key : {QStringLiteral("args"), QStringLiteral("capabilities"),
                            QStringLiteral("optional_capabilities"), QStringLiteral("actions")}) {
        if (object.contains(key) && !object.value(key).isArray())
            return fail(QStringLiteral("Extension manifest lists must be arrays"));
    }
    result.status.name = object.value(QStringLiteral("name")).toString();
    result.status.version = object.value(QStringLiteral("version")).toString();
    result.status.publisher = object.value(QStringLiteral("publisher")).toString();
    if (result.status.name.isEmpty() || result.status.name.size() > 80
        || result.status.version.isEmpty() || result.status.version.size() > 80
        || result.status.publisher.size() > 256)
        return fail(QStringLiteral("Invalid extension name, version or publisher"));
    const QString executable = object.value(QStringLiteral("executable")).toString();
    const QFileInfo executableInfo(QDir(QFileInfo(path).absolutePath()).absoluteFilePath(executable));
    if (executable.isEmpty() || !executableInfo.isFile() || !executableInfo.isExecutable()
        || executableInfo.permission(QFile::WriteOther))
        return fail(QStringLiteral("Extension executable must be a non-world-writable executable file"));
    result.status.executable = executableInfo.canonicalFilePath();
    const auto args = object.value(QStringLiteral("args")).toArray();
    if (args.size() > 64) return fail(QStringLiteral("Too many extension arguments"));
    for (const auto &arg : args) {
        if (!arg.isString() || arg.toString().size() > 4096 || arg.toString().contains(QChar::Null))
            return fail(QStringLiteral("Invalid extension argument"));
        result.arguments.append(arg.toString());
    }
    const QStringList supported{QStringLiteral("actions"), QStringLiteral("media.resolve"),
        QStringLiteral("playback.report"), QStringLiteral("connections"), QStringLiteral("work.status"),
        QStringLiteral("auth.interaction"), ExtensionCatalogue::capability, ExtensionArtwork::capability,
        QStringLiteral("lease"), QStringLiteral("library.read"), QStringLiteral("library.command"),
        QStringLiteral("playlists.write"), QStringLiteral("radio")};
    const QStringList optionalOnly{ExtensionSecrets::capability, QStringLiteral("library.files")};
    QSet<QString> declared;
    for (const auto &key : {QStringLiteral("capabilities"), QStringLiteral("optional_capabilities")}) {
        const bool required = key == QStringLiteral("capabilities");
        const auto list = object.value(key).toArray();
        if (list.size() > 64) return fail(QStringLiteral("Too many extension capabilities"));
        for (const auto &capability : list) {
            const QString token = capability.toString();
            if (!idPattern.match(token).hasMatch() || declared.contains(token))
                return fail(QStringLiteral("Invalid or duplicate extension capability"));
            declared.insert(token);
            if (required) {
                result.status.capabilities.append(token);
                if (!supported.contains(token)) return fail(QStringLiteral("Unsupported required extension capability"));
            } else {
                result.status.optionalCapabilities.append(token);
                if (supported.contains(token) || optionalOnly.contains(token))
                    result.status.availableOptional.append(token);
            }
        }
    }
    const auto slotsValue = object.value(QStringLiteral("secret_slots"));
    if (result.status.optionalCapabilities.contains(ExtensionSecrets::capability)) {
        const auto registered = slotsValue.toArray();
        if (!declared.contains(QStringLiteral("connections")) || registered.isEmpty() || registered.size() > 16)
            return fail(QStringLiteral("Extension secrets require connections and one to sixteen registered slots"));
        static const QRegularExpression slotPattern(QStringLiteral("\\A[a-z0-9][a-z0-9.-]{0,63}\\z"));
        for (const auto &value : registered) {
            const auto slot = value.toString();
            if (!slotPattern.match(slot).hasMatch() || result.secretSlots.contains(slot))
                return fail(QStringLiteral("Invalid or duplicate secret slot"));
            result.secretSlots.append(slot);
        }
    } else if (!slotsValue.isUndefined()) {
        return fail(QStringLiteral("Secret slots require the optional secrets capability"));
    }
    QSet<QString> actionIds;
    const auto actions = object.value(QStringLiteral("actions")).toArray();
    if (actions.size() > 100) return fail(QStringLiteral("Too many extension actions"));
    for (const auto &value : actions) {
        const auto action = value.toObject();
        ExtensionAction a{action.value(QStringLiteral("id")).toString(),
                          action.value(QStringLiteral("label")).toString(),
                          action.value(QStringLiteral("placement")).toString(),
                          action.value(QStringLiteral("input")).toString()};
        if (!declared.contains(QStringLiteral("actions"))
            || !idPattern.match(a.id).hasMatch() || actionIds.contains(a.id)
            || a.label.isEmpty() || a.label.size() > 80 || a.label.contains(QLatin1Char('\n'))
            || (a.placement != QStringLiteral("extensions-menu") && a.placement != QStringLiteral("catalogue"))
            || (a.input != QStringLiteral("none") && a.input != QStringLiteral("text")))
            return fail(QStringLiteral("Invalid extension action"));
        if (const auto catalogue = action.value(QStringLiteral("catalogue")); !catalogue.isUndefined()) {
            a.catalogue = ExtensionCatalogue::Wire::invocation(catalogue);
            if (!declared.contains(ExtensionCatalogue::capability) || !a.catalogue)
                return fail(QStringLiteral("Invalid native catalogue action declaration"));
        }
        actionIds.insert(a.id);
        result.status.actions.append(a);
    }
    const auto destinations = object.value(QStringLiteral("destinations"));
    if (declared.contains(ExtensionCatalogue::capability)) {
        const auto rows = destinations.toArray();
        if (destinations.isUndefined())
            result.status.destinations.append({QStringLiteral("library"), QStringLiteral("Catalogue")});
        else if (!destinations.isArray() || rows.isEmpty() || rows.size() > 16)
            return fail(QStringLiteral("Catalogue requires one to sixteen destinations"));
        QSet<QString> ids;
        for (const auto &row : rows) {
            const auto entry = row.toObject();
            const auto destinationId = entry.value(QStringLiteral("id")).toString();
            const auto label = entry.value(QStringLiteral("label")).toString();
            if (entry.size() != 2 || !idPattern.match(destinationId).hasMatch() || ids.contains(destinationId)
                || label.trimmed().isEmpty() || label.size() > 80 || !label.isValidUtf16()
                || std::ranges::any_of(label, [](QChar character) {
                    return character.category() == QChar::Other_Control
                        || character.category() == QChar::Separator_Line
                        || character.category() == QChar::Separator_Paragraph;
                }))
                return fail(QStringLiteral("Invalid or duplicate catalogue destination"));
            ids.insert(destinationId);
            result.status.destinations.append({destinationId, label});
        }
    } else if (!destinations.isUndefined()) {
        return fail(QStringLiteral("Catalogue destinations require the catalogue capability"));
    }
    QFile binary(result.status.executable);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!binary.open(QIODevice::ReadOnly) || !hash.addData(&binary))
        return fail(QStringLiteral("Cannot fingerprint extension executable"));
    const QByteArray binaryHash = hash.result();
    hash.reset();
    hash.addData(bytes);
    hash.addData(QByteArray(1, '\0'));
    hash.addData(result.status.executable.toUtf8());
    hash.addData(QByteArray(1, '\0'));
    hash.addData(binaryHash);
    result.fingerprint = hash.result().toHex();
    result.valid = true;
    result.status.state = ExtensionStatus::State::Disabled;
    return result;
}

QVector<ExtensionManifest> discover(const QStringList &directories)
{
    QVector<ExtensionManifest> result;
    QSet<QString> seenPaths;
    QHash<QString, qsizetype> ids;
    for (const auto &directory : directories) {
        QDir dir(directory);
        for (const auto &entry : dir.entryInfoList({QStringLiteral("*.extension.json")}, QDir::Files, QDir::Name)) {
            const QString canonical = entry.canonicalFilePath();
            if (seenPaths.contains(canonical)) continue;
            seenPaths.insert(canonical);
            auto manifest = read(entry.absoluteFilePath());
            const auto previous = ids.constFind(manifest.status.id);
            if (previous != ids.cend()) {
                auto &other = result[*previous];
                other.valid = false;
                other.status.state = ExtensionStatus::State::Refused;
                other.status.message = other.status.lastError = QStringLiteral("Duplicate extension identifier");
                continue;
            }
            ids.insert(manifest.status.id, result.size());
            result.append(std::move(manifest));
        }
    }
    return result;
}
}
