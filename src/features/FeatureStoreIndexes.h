#pragma once

#include <array>

// Secondary indexes a current feature store carries. The writer creates every
// one on each open and `muzaiten features indexes` adds those an existing store
// lacks; readers look them up by name to tell whether a store has them.
namespace FeatureStoreIndexes {

struct Index {
    const char *name;
    const char *definition;
};

inline constexpr std::array<Index, 1> all{{
    // Resolving a radio pick asks which files share a pick's content group, and
    // grouping asks the same question in bulk. Without this the lookup is a
    // full scan of `files`, which at library scale is the dominant cost of
    // putting a single pick in the queue.
    {"idx_files_content_group",
     "CREATE INDEX IF NOT EXISTS idx_files_content_group ON files(content_group_id)"},
}};

} // namespace FeatureStoreIndexes
