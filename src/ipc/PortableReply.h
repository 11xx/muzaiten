#pragma once

#include "native/JsonFwd.h"

namespace muzaiten::domain {
struct CoreError;
struct PortableImportOutcome;
}

namespace IpcSocket {
muzaiten::native::Json portableError(const muzaiten::domain::CoreError &error);
muzaiten::native::Json portableReceipt(const muzaiten::domain::PortableImportOutcome &result);
}
