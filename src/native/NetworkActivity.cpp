#include "native/NetworkActivity.h"

#include "native/Utf8.h"

#include <chrono>
#include <map>
#include <mutex>
#include <utility>

namespace muzaiten::native {
namespace {

// Hosts beyond this share one row, so that a busy session stays bounded.
constexpr std::size_t maxContacts = 256;

struct Ledger {
    std::mutex mutex;
    std::map<std::pair<NetworkUse, std::string>, NetworkContact> contacts;
};

Ledger &ledger()
{
    static Ledger instance;
    return instance;
}

} // namespace

const std::array<NetworkUseInfo, 10> &networkUses()
{
    static constexpr std::array<NetworkUseInfo, 10> uses{{
        {NetworkUse::Scrobble, "scrobble", "Sending listens",
         "The song you play or finished: title, artist, album, length, MusicBrainz IDs and the time. Your sign-in for that service."},
        {NetworkUse::ListenImport, "listen-import", "Importing listens", "Your user name or sign-in for that service."},
        {NetworkUse::RecordingLookup, "recording-lookup", "Looking up recordings", "MusicBrainz IDs from your files."},
        {NetworkUse::FingerprintLookup, "fingerprint-lookup", "Identifying songs by sound",
         "A sound fingerprint and the length of each song, with your AcoustID key."},
        {NetworkUse::Stream, "stream", "Playing from a service", "The address of the song, which can hold an access key."},
        {NetworkUse::ExtensionRelease, "extension-release", "Checking extension releases", "The name of the extension's repository."},
        {NetworkUse::ExtensionHelper, "extension", "Extensions",
         "Whatever the extension sends. It uses the network by itself, and muzaiten cannot see what."},
        {NetworkUse::PlaylistImport, "playlist-import", "Importing an online playlist", "The link of the playlist, through yt-dlp."},
        {NetworkUse::ModelDownload, "model-download", "Downloading the sound model", "Nothing about your library."},
        {NetworkUse::MusicPlayerDaemon, "mpd", "Reading an MPD library", "Requests for its list of songs, and its password if you set one."},
    }};
    return uses;
}

void NetworkActivity::record(NetworkUse use, std::string_view to, std::uint64_t bytesSent)
{
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    auto &store = ledger();
    const std::scoped_lock lock(store.mutex);
    std::pair key{use, toLowerAscii(to)};
    if (store.contacts.size() >= maxContacts && !store.contacts.contains(key)) key.second = "other hosts";
    auto &contact = store.contacts[key];
    contact.use = use;
    contact.to = key.second;
    contact.count += 1;
    contact.bytesSent += bytesSent;
    contact.lastAt = now;
}

std::vector<NetworkContact> NetworkActivity::contacts()
{
    auto &store = ledger();
    const std::scoped_lock lock(store.mutex);
    std::vector<NetworkContact> out;
    out.reserve(store.contacts.size());
    for (const auto &[key, contact] : store.contacts) out.push_back(contact);
    return out;
}

void NetworkActivity::clearForTesting()
{
    auto &store = ledger();
    const std::scoped_lock lock(store.mutex);
    store.contacts.clear();
}

} // namespace muzaiten::native
