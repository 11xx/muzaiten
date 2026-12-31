#pragma once

#include "domain/HistoryStore.h"
#include "native/Json.h"

#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace LegacyReturn {

// Private, writable copies of the four older databases.
struct OlderStores {
    std::string library, playlists, history, state;
    std::string extensions; // Only read. Empty when the older player never connected a service.
    // Raising the schema of an old copy adds genre aliases nobody chose. These are the ones it had.
    std::set<std::string, std::less<>> genreAliases;
    std::string radioProfiles; // See NewerStores.
};

// The adopted library a listener has used since the upgrade. The runtime
// databases are private copies. The pair is only read.
struct NewerStores {
    const muzaiten::domain::HistoryPath &selected;
    // The generation the upgrade created. A restored checkpoint descends from it.
    const muzaiten::domain::HistoryPath &adopted;
    // Every other generation of the profile. A restored checkpoint knows no
    // file paths until the next scan, and its ancestors do.
    std::vector<muzaiten::domain::HistoryPath> others;
    const muzaiten::native::Json &adoption; // The adoption receipt.
    std::string runtimeLibrary, runtimeState, deliveries, extensions; // The last two can be empty.
    std::string features;      // The audio index both sides share. Can be missing.
    std::string radioProfiles; // Only of an isolated profile, where each side has its own.
    // The upgrade copied the player state settings and the scan switches of an
    // ordinary profile. A library setting it left out starts from its default.
    bool settingsCopied = false;
};

// What goes back, and what only the newer form can hold.
class Changes {
public:
    static constexpr std::size_t maxNames = 50, maxNameBytes = 200;

    void carry(std::string_view kind, std::int64_t count = 1);
    void keep(std::string_view kind, std::string name = {}, std::int64_t count = 1);
    std::int64_t carried(std::string_view kind) const;
    bool nothingCarried() const { return m_carried.empty(); }
    muzaiten::native::Json json() const;
    std::string text() const;

private:
    struct Kept {
        std::int64_t count = 0;
        std::vector<std::string> names;
    };
    std::map<std::string, std::int64_t, std::less<>> m_carried;
    std::map<std::string, Kept, std::less<>> m_kept;
};

// Finds what changed since the upgrade and writes it to the copies. Rows that
// nobody touched keep their bytes. A second call on the same copies finds
// nothing to carry. Throws domain failures and StartupStorage::Failure.
Changes carryChanges(const OlderStores &older, const NewerStores &newer, const std::function<bool()> &stopped);

} // namespace LegacyReturn
