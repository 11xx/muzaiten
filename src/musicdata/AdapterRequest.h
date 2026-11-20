#pragma once

#include "AdapterStore.h"

namespace muzaiten::musicdata {

HistorySelection readAdapterSelection(const char *path, const AdapterOptions &options);
SharingOptions readAdapterPolicy(const char *path, const AdapterOptions &options);

}
