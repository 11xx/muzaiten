#pragma once

#include <QString>
#include <QStringView>
#include <optional>

struct MediaRef {
    QString extensionId;
    QString item;
    QString toUri() const;
    static std::optional<MediaRef> fromUri(QStringView uri);
};
bool isExtensionMedia(QStringView path);
