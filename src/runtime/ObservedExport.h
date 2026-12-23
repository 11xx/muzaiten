#pragma once

#include "runtime/JsonQt.h"
#include "musicdata/DocumentReader.h"
#include "musicdata/TransformIO.h"

#include <filesystem>
#include <string>

namespace ObservedExport {
inline bool publish(const muzaiten::native::Json &result, const QString &file)
{
    using namespace Qt::StringLiterals;
    namespace md = muzaiten::musicdata;
    if (!file.startsWith(u'/') || file.contains(QChar::Null) || file.size() > 4096
        || !file.endsWith(".mzt"_L1, Qt::CaseInsensitive)) return false;
    const std::string encoded = file.toUtf8().toStdString();
    const std::filesystem::path filePath(encoded);
    std::string normalized = filePath.lexically_normal().string();
    while (normalized.size() > 1 && normalized.back() == '/') normalized.pop_back();
    if (normalized != encoded) return false;
    const std::filesystem::path parent = filePath.parent_path();
    std::error_code ec;
    const std::filesystem::path canonicalParent = std::filesystem::canonical(parent, ec);
    if (ec || canonicalParent != parent) return false;
    try {
        const auto bytes = QByteArray::fromBase64(muzaiten::jsonqt::qstr(result, "mzt_base64").toLatin1(),
                                                 QByteArray::AbortOnBase64DecodingErrors);
        if (bytes.isEmpty()) return false;
        md::TransformContext context({});
        md::OutputStage stage(encoded.c_str(), context);
        stage.output().write(bytes.constData(), bytes.size());
        if (md::readDocument(stage.rewind()).carrier != md::Carrier::Mzt) return false;
        stage.publish();
        return true;
    } catch (const md::CodecError &) {
        return false;
    } catch (const std::system_error &) {
        return false;
    }
}
}
