#pragma once

#include "AdapterStore.h"

namespace muzaiten::musicdata {

Value readAdapterRequest(const char *path, const AdapterOptions &options, std::string_view twinMember = {});
Value readAdapterRequest(std::istream &input, const AdapterOptions &options, std::string_view twinMember = {});
HistorySelection readAdapterSelection(const char *path, const AdapterOptions &options);
SharingOptions readAdapterPolicy(const char *path, const AdapterOptions &options);

}
