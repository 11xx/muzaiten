#pragma once

#include "extensions/ExtensionArtwork.h"
#include <QDeadlineTimer>
#include <atomic>
#include <functional>
#include <memory>

namespace ExtensionArtwork {
struct Root;
struct Permit {
    QDeadlineTimer deadline{deadlineMs, Qt::PreciseTimer};
    std::atomic_bool canceled = false;
    bool active() const { return !canceled && !deadline.hasExpired(); }
};
struct StagedFile {
    QString path, mime;
    QByteArray sha256;
    qsizetype size;
};
struct CheckedImage {
    Image image;
    QString error;
};

std::shared_ptr<const Root> pinRoot(const QString &path, const Permit &permit);
bool rootMatchesPath(const Root &root, const QString &path);
std::optional<StagedFile> stagedFile(const QJsonObject &value, QStringView ticket, QString &error);
CheckedImage verify(const Root &root, const StagedFile &file, const ExtensionCatalogue::Artwork &descriptor,
                    const Permit &permit, std::optional<Size> rendition = {});

using DecodeHook = std::function<void(const Permit &)>;
DecodeHook setDecodeHookForTesting(DecodeHook hook);
}
