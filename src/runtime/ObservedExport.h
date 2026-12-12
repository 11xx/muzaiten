#pragma once

#include "musicdata/DocumentReader.h"
#include "musicdata/TransformIO.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonObject>

namespace ObservedExport {
inline bool publish(const QJsonObject &result, const QString &file)
{
    using namespace Qt::StringLiterals;
    namespace md = muzaiten::musicdata;
    if (!file.startsWith(u'/') || file.contains(QChar::Null) || file.size() > 4096
        || !file.endsWith(".mzt"_L1, Qt::CaseInsensitive) || QDir::cleanPath(file) != file
        || QFileInfo(file).dir().canonicalPath() != QFileInfo(file).path()) return false;
    try {
        const auto bytes = QByteArray::fromBase64(result["mzt_base64"_L1].toString().toLatin1(),
                                                 QByteArray::AbortOnBase64DecodingErrors);
        if (bytes.isEmpty()) return false;
        md::TransformContext context({});
        md::OutputStage stage(QFile::encodeName(file).constData(), context);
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
