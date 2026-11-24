#pragma once

#include <QJsonObject>

namespace muzaiten::domain {
struct CoreError;
struct PortableImportOutcome;
}

namespace IpcSocket {
QJsonObject portableError(const muzaiten::domain::CoreError &error);
QJsonObject portableReceipt(const muzaiten::domain::PortableImportOutcome &result);
}
