#pragma once

#include "app/StoreFile.h"
#include "native/Json.h"

#include <QString>
#include <QVector>
#include <functional>

// Text -> CLAP query vector through the muzaiten features command.
// Shared by muzaiten and the GUI so both speak the same discovery,
// timeout, and error language. Blocking: run it off the UI thread.
namespace QueryEmbedding {

struct Result {
    QVector<float> vector;
    muzaiten::native::Json metadata = muzaiten::native::Json::object(); // provider result: model identity + revision
    QString error;        // empty on success

    bool ok() const { return !vector.isEmpty(); }
};

// Parses a raw JSON vector payload: bare array, or an object carrying
// "vector"/"embedding". Used for --query-vector-json style inputs too.
QVector<float> parseVectorJson(const QByteArray &json, QString *error);

// Spawns the query helper with the caller's selected stores and parses its JSON.
Result viaFeatures(const QString &text, const StoreFile &settings, const QString &featuresPath,
                   int timeoutMs, const std::function<bool()> &canceled = {});

} // namespace QueryEmbedding
