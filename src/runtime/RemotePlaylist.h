#pragma once

#include "extensions/ExtensionTypes.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace RemotePlaylist {

struct Row {
    std::string item;
    std::string key;
    std::string title;
    std::optional<std::int64_t> addedAtMs;
    bool operator==(const Row &) const = default;
};

struct Plan {
    std::string mode;
    std::string error;
    std::vector<ExtensionPlaylistDiffOp> ops;
    std::vector<Row> expected;
    muzaiten::native::Json affected = muzaiten::native::Json::array();
    int added = 0;
    int moved = 0;
    int readded = 0;
    int removed = 0;
    std::string newTitle;
    std::string description;
    bool partialSource = false;

    bool switchOnly() const;
    bool isCreate() const;
    bool confirmed(const muzaiten::native::Json &args) const;
    muzaiten::native::Json preview(const ExtensionPlaylistDetail &before) const;
    muzaiten::native::Json createPreview(int skipped = 0) const;
};

muzaiten::native::Json editableTargets(const ExtensionPlaylistList &list, const std::string &only = {});
bool complete(const ExtensionPlaylistDetail &detail);
bool sameSnapshot(const ExtensionPlaylistDetail &before, const ExtensionPlaylistDetail &fresh);
Plan plan(const ExtensionPlaylistDetail &before, const std::vector<Row> &desired, const std::string &mode);
Plan planSync(const ExtensionPlaylistDetail &before, const std::vector<Row> &desired,
              const std::string &desiredTitle, bool sourceComplete);
Plan planCreate(const std::string &title, const std::string &description, const std::vector<Row> &desired);
Plan planSelected(const ExtensionPlaylistDetail &before, const muzaiten::native::Json &basis,
                  const muzaiten::native::Json &projection, const muzaiten::native::Json &hunkIds);
bool matchesEffects(const ExtensionPlaylistDetail &before, const Plan &plan, const ExtensionPlaylistDetail &after);
bool verified(const ExtensionPlaylistDetail &before, const Plan &plan,
              const ExtensionPlaylistApplyResult &receipt, const ExtensionPlaylistDetail &after);
bool verifiedCreate(const Plan &plan, const ExtensionPlaylistApplyResult &receipt,
                    const ExtensionPlaylistDetail &after);

} // namespace RemotePlaylist
