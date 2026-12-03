#pragma once

#include "domain/CoreViews.h"

#include <memory>
#include <string_view>

namespace muzaiten::domain {

namespace detail { class SourceIndexWriter; }

struct LocalSourceAddress {
    std::string locator;
    std::optional<bool> managedPresent = {};
    std::int64_t scanRoot = 0;
    bool operator==(const LocalSourceAddress &) const = default;
};

struct ListingSourceAddress {
    std::string service, key;
    bool accountScoped;
    std::optional<std::string> instance;
    // An empty owner is meaningful only after a successful lookup.
    std::optional<ListingObservationOwner> owner = {};
    bool ownerRead = false;
    bool operator==(const ListingSourceAddress &) const = default;
};

struct IndexedSource {
    RecordingSource accepted;
    std::variant<LocalSourceAddress, ListingSourceAddress> address;
    bool operator==(const IndexedSource &) const = default;
};

struct IndexedRecordingSources {
    std::string canonical;
    std::vector<IndexedSource> sources;
    std::vector<std::string> members;
    bool operator==(const IndexedRecordingSources &) const = default;
};

// Immutable installation-trust projection. Every alias of a recording with
// accepted sources points to the same entry.
class SourceIndex {
public:
    std::shared_ptr<const IndexedRecordingSources> find(std::string_view recording) const;
    std::uint64_t revision() const;
    bool rootAvailable(std::int64_t root) const;

private:
    friend class detail::SourceIndexWriter;
    struct Data;
    explicit SourceIndex(std::shared_ptr<const Data> contents) : data(std::move(contents)) {}
    std::shared_ptr<const Data> data;
};

}
