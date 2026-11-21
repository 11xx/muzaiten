#include "domain/RatingPublicationProof.h"

#include <QDataStream>
#include <QIODevice>

#include <algorithm>

namespace muzaiten::domain {
namespace {

void writeWitness(QDataStream &stream, const ScanReadWitness &value)
{
    stream << qint64(value.signature.size) << qint64(value.signature.mtimeSeconds)
        << qint32(value.signature.mtimeNanoseconds.value_or(-1)) << quint64(value.device) << quint64(value.inode)
        << qint64(value.ctimeSeconds) << qint32(value.ctimeNanoseconds);
}

ScanReadWitness readWitness(QDataStream &stream)
{
    qint64 size = 0, modified = 0, changed = 0;
    qint32 mtimeNS = -1, ctimeNS = -1;
    quint64 device = 0, inode = 0;
    stream >> size >> modified >> mtimeNS >> device >> inode >> changed >> ctimeNS;
    return {{size, modified, mtimeNS}, device, inode, changed, ctimeNS};
}

void writeFields(QDataStream &stream, const FileRatingFields &fields)
{
    for (const auto *field : {&fields.rating, &fields.fmps}) {
        stream << field->has_value();
        if (*field) stream << **field;
    }
}

FileRatingFields readFields(QDataStream &stream)
{
    FileRatingFields fields;
    for (auto *field : {&fields.rating, &fields.fmps}) {
        bool present = false;
        stream >> present;
        if (present) stream >> field->emplace();
    }
    return fields;
}

}

bool RatingPublicationProof::validName(std::string_view name)
{
    return name.starts_with(".muzaiten-rating-edit_") && name.size() == 48
        && std::ranges::all_of(name.substr(22), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z'); });
}

QByteArray RatingPublicationProof::manifest() const
{
    QByteArray encoded;
    QDataStream stream(&encoded, QIODevice::WriteOnly);
    stream.setVersion(QDataStream::Qt_6_0);
    stream << quint32(retired ? 2 : 1) << QByteArray::fromStdString(sourcePath) << QByteArray::fromStdString(sideName)
        << quint64(parentDevice) << quint64(parentInode) << quint64(sideInode);
    writeWitness(stream, before);
    writeWitness(stream, output);
    stream << beforeHash << outputHash << attributes << preservedHeader << preservedTail;
    writeFields(stream, previousFields);
    writeFields(stream, intendedFields);
    return encoded;
}

std::expected<RatingPublicationProof, QString> RatingPublicationProof::restore(const QByteArray &manifest)
{
    if (manifest.size() > 8192) return std::unexpected(QStringLiteral("Invalid rating journal"));
    RatingPublicationProof pending;
    QDataStream stream(manifest);
    stream.setVersion(QDataStream::Qt_6_0);
    quint32 version = 0;
    quint64 device = 0, parent = 0, side = 0;
    QByteArray path, name;
    stream >> version >> path >> name >> device >> parent >> side;
    pending.before = readWitness(stream);
    pending.output = readWitness(stream);
    stream >> pending.beforeHash >> pending.outputHash >> pending.attributes >> pending.preservedHeader >> pending.preservedTail;
    pending.previousFields = readFields(stream);
    pending.intendedFields = readFields(stream);
    if ((version != 1 && version != 2) || stream.status() != QDataStream::Ok || !stream.atEnd()
        || !path.startsWith('/') || path.contains('\0') || path.endsWith('/')
        || (!name.isEmpty() && !validName(name.toStdString())) || pending.beforeHash.size() != 32
        || pending.outputHash.size() != 32 || pending.attributes.size() != 32
        || pending.preservedHeader.size() != 32 || pending.preservedTail.size() != 32)
        return std::unexpected(QStringLiteral("Invalid rating journal"));
    pending.retired = version == 2;
    pending.sourcePath = path.toStdString();
    pending.sideName = name.toStdString();
    pending.parentDevice = device;
    pending.parentInode = parent;
    pending.sideInode = side;
    return pending;
}

}
