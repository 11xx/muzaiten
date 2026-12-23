#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// What testing a destination's address and credentials found.
//
// A test that never got an answer is its own outcome, not a rejection: nothing
// about the token can be read from a request that failed to reach the service,
// and reporting one as the other sends the user hunting for a credential that
// was never in question.
struct ScrobbleTestResult {
    enum class Outcome {
        Accepted,      // the service answered and accepted the credentials
        Rejected,      // the service answered and refused them
        StorageUnavailable,
        Unanswered,    // no verdict arrived, so the credentials were never judged
    };

    Outcome outcome = Outcome::Unanswered;
    std::string userName;   // who the credentials belong to, when accepted
    std::string error;      // what stopped the test, when unanswered
};

// Shared authorization gate for cross-thread scrobble and token-validation
// dispatch. Revocation and request dispatch serialize on `mutex`, so no
// request authorized by a permit can start after revoke() returns.
struct ScrobblePermitState final {
    std::mutex mutex;
    std::atomic_bool active{true};

    bool current() const noexcept { return active.load(std::memory_order_acquire); }

    void revoke() noexcept
    {
        std::lock_guard lock(mutex);
        active.store(false, std::memory_order_release);
    }

    template <typename Fn>
    bool dispatchIfCurrent(Fn &&fn)
    {
        std::lock_guard lock(mutex);
        if (!active.load(std::memory_order_acquire)) {
            return false;
        }
        std::forward<Fn>(fn)();
        return true;
    }
};

using ScrobblePermit = std::shared_ptr<ScrobblePermitState>;
inline ScrobblePermit makeScrobblePermit() { return std::make_shared<ScrobblePermitState>(); }
inline bool scrobbleCurrent(const ScrobblePermit &permit) { return !permit || permit->current(); }
inline void revokeScrobblePermit(const ScrobblePermit &permit) { if (permit) permit->revoke(); }
template <typename Fn>
inline bool scrobbleDispatchIfCurrent(const ScrobblePermit &permit, Fn &&fn)
{
    if (!permit) {
        std::forward<Fn>(fn)();
        return true;
    }
    return permit->dispatchIfCurrent(std::forward<Fn>(fn));
}

// One place a listen can be delivered to. Two destinations are reserved and
// always present: Last.fm and the official ListenBrainz service. Beyond those,
// the user may configure any number of ListenBrainz-compatible servers (Koito
// and friends), each with its own URL, credentials, and delivery backlog.
//
// A destination's `id` is its permanent identity. It keys the delivery rows and
// the stored token, so it survives a rename or a URL change: pointing a custom
// destination at a moved server keeps the backlog that was owed to it. Minted
// UUID-style ids are opaque and never reused, so a deleted destination's rows
// can never be inherited by a later one.
struct ScrobbleDestination {
    enum class Type {
        LastFm,
        ListenBrainzCompatible,
    };

    std::string id;
    Type type = Type::ListenBrainzCompatible;
    std::string name;
    std::string apiRoot;   // canonical ListenBrainz API root; unused for Last.fm
    bool enabled = false;

    // The reserved destinations cannot be removed, and neither their type nor
    // their URL is editable; only custom ones are fully user-owned.
    bool isReserved() const;
    bool operator==(const ScrobbleDestination &) const = default;
};

// A configured set of destinations. Round-trips through the library settings
// store as one JSON document.
struct ScrobbleDestinationSet {
    std::vector<ScrobbleDestination> items;

    const ScrobbleDestination *find(std::string_view id) const;
    // Appends a ListenBrainz-compatible destination with a freshly minted,
    // opaque id that is never deliberately reused.
    std::string addCustom(std::string name, std::string apiRoot, bool enabled);
    bool setEnabled(std::string_view id, bool enabled);
};

namespace ScrobbleDestinationConfig {

// Reserved ids. These are also the legacy per-service flag names in the listen
// history, which is what lets the old owed/sent columns migrate across without
// remapping identity.
std::string lastFmId();
std::string listenBrainzId();
bool isCustomId(std::string_view id);

// The two reserved destinations, disabled, in display order.
ScrobbleDestinationSet defaults();

// Parse a stored document. Anything malformed degrades to the defaults rather
// than dropping the user's configuration silently; the reserved destinations are
// re-inserted if absent, and custom entries with an invalid UUID-style id are
// discarded. A custom entry's address is normalized on load and the entry is
// discarded if it cannot be, so a document written by hand or by an older build
// cannot load an address the Add flow would refuse.
ScrobbleDestinationSet fromJson(std::string_view json);
std::string toJson(const ScrobbleDestinationSet &destinations);

// Settings key holding the destination document.
std::string documentSettingKey();

// Prefix for token rows owned by custom destinations.
std::string customTokenSettingPrefix();

// Returns keys for custom token rows whose embedded destination id is absent
// from the loaded destination set.
std::vector<std::string> orphanTokenKeys(const std::vector<std::string> &tokenKeys,
                                         const ScrobbleDestinationSet &loaded);

using SettingReader = std::function<std::string(const std::string &key)>;
using SettingWriter = std::function<void(const std::string &key, const std::string &value)>;

// Reads the configured set. On the first read after upgrading, when no document
// exists yet, the reserved destinations inherit their enabled state from the
// long-standing `lastfm.enabled` / `listenbrainz.enabled` settings, so a user
// who had scrobbling on keeps it on.
ScrobbleDestinationSet load(const SettingReader &read);
void save(const SettingWriter &write, const ScrobbleDestinationSet &destinations);
// Settings key holding one destination's token. The reserved destinations keep
// their long-standing keys so existing credentials survive untouched.
//
// Empty for a destination that stores no token of its own (Last.fm holds a
// session key instead) and for an unrecognized id. Callers that write must
// check: an empty key names no row, so writing under it would store a
// credential where nothing will ever look for it or clear it.
std::string tokenSettingKey(std::string_view id);

}   // namespace ScrobbleDestinationConfig
