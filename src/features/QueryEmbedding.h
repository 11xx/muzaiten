#pragma once

#include "app/StoreFile.h"
#include "native/Json.h"

#include <functional>
#include <string>
#include <string_view>
#include <vector>

// Text -> CLAP query vector through the muzaiten features command.
// Shared by muzaiten and the GUI so both speak the same discovery,
// timeout, and error language. Blocking: run it off the UI thread.
namespace QueryEmbedding {

struct Result {
    std::vector<float> vector;
    muzaiten::native::Json metadata = muzaiten::native::Json::object(); // provider result: model identity + revision
    std::string error;        // empty on success

    bool ok() const { return !vector.empty(); }
};

// Parses a raw JSON vector payload: bare array, or an object carrying
// "vector"/"embedding". Used for --query-vector-json style inputs too.
std::vector<float> parseVectorJson(std::string_view json, std::string *error);

// Spawns the query helper with the caller's selected stores and parses its JSON.
Result viaFeatures(const std::string &text, const StoreFile &settings, const std::string &featuresPath,
                   int timeoutMs, const std::function<bool()> &canceled = {});

} // namespace QueryEmbedding
