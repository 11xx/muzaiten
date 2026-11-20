#pragma once

#include "AdapterStore.h"

namespace muzaiten::musicdata {

Value readAdapterRequest(const char *path, const AdapterOptions &options);
Value readAdapterRequest(std::istream &input, const AdapterOptions &options);
HistorySelection readAdapterSelection(const char *path, const AdapterOptions &options);
SharingOptions readAdapterPolicy(const char *path, const AdapterOptions &options);

}
