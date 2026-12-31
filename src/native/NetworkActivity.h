#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace muzaiten::native {

// Every reason for which the program contacts another computer. A request
// without a reason is refused unless it stays on this computer, so a new use of
// the network needs an entry here, with a sentence for the listener.
enum class NetworkUse : std::uint8_t {
    Unstated,
    Scrobble,
    ListenImport,
    RecordingLookup,
    FingerprintLookup,
    Stream,
    ExtensionRelease,
    ExtensionHelper,
    PlaylistImport,
    ModelDownload,
    MusicPlayerDaemon,
};

struct NetworkUseInfo {
    NetworkUse use;
    std::string_view id;
    std::string_view title;
    // What leaves this computer, in the listener's words.
    std::string_view sends;
};

const std::array<NetworkUseInfo, 10> &networkUses();

struct NetworkContact {
    NetworkUse use = NetworkUse::Unstated;
    // A host name, or the extension's ID when a helper picks its own hosts.
    std::string to;
    std::uint64_t count = 0;
    std::uint64_t bytesSent = 0;
    std::int64_t lastAt = 0;
};

// Contacts of this process since it started, kept in memory only. Holds host
// names and totals, never addresses, titles or credentials. Safe on any thread.
class NetworkActivity final {
public:
    static void record(NetworkUse use, std::string_view to, std::uint64_t bytesSent = 0);
    static std::vector<NetworkContact> contacts();
    static void clearForTesting();
};

} // namespace muzaiten::native
