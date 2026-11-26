#pragma once

#include "domain/CoreStore.h"

namespace muzaiten::domain {

struct ImportPortable {
    std::filesystem::path file;
    std::vector<std::filesystem::path> ancestors;
    std::shared_ptr<const std::atomic_bool> cancelled = {};
};

struct ExportPortable {
    musicdata::Carrier carrier;
    std::filesystem::path file;
    std::string selection;
    std::vector<std::string> histories = {};
    bool sharing = false;
    std::shared_ptr<const std::atomic_bool> cancelled = {};
    bool includePersonal = false;
    bool includeUnclassified = false;
};

struct PortableOrderProposal {
    std::string digest, revision;
    std::size_t occurrences;
    bool retired;
};

CoreResult<std::vector<PortableOrderProposal>> portableOrderProposals(const CorePath &path, std::string_view playlist);
CoreResult<std::vector<CorePlaylistOccurrence>> portableProposalOrder(const CorePath &path,
    std::string_view playlist, std::string_view digest, std::size_t first = 0);

struct PortableImportOutcome {
    musicdata::Carrier carrier = musicdata::Carrier::Mzt;
    std::size_t playlists = 0, proposals = 0, listens = 0;
    std::uint64_t coreFrontier = 0, historyFrontier = 0;
    bool replayed = false;
};

}
