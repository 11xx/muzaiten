#pragma once

#include <QString>

struct Artist {
    qint64 id = 0;
    QString name;
    QString sortName;
    int albumCount = 0;
    QString browseId = {};
    QString browseDetail = {};

    QString selectionKey() const { return browseId.isEmpty() ? name : browseId; }
};

