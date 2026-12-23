#pragma once

#include "app/AppPaths.h"
#include "native/JsonFwd.h"

#include <cstdint>
#include <string>
#include <vector>

struct ExtensionPlaylistDetail;

// A profile-local archive. Construction does no I/O. Only accepted, cumulative
// playlist details may be observed. Read records carry evidence, never authority.
class ObservedPlaylists final {
public:
    struct ArtworkReceipt {
        std::string recordingId;
        std::string listingId;
        std::string sha256;
    };

    explicit ObservedPlaylists(const AppPaths::Profile &profile) : m_profile(profile) {}

    muzaiten::native::Json list(std::string *error = nullptr) const;
    muzaiten::native::Json history(const std::string &id, std::string *error = nullptr) const;
    muzaiten::native::Json read(const std::string &id, const std::string &revision = {}, std::string *error = nullptr) const;
    muzaiten::native::Json lookup(const std::string &service, const std::string &account, const std::string &key,
                                  std::string *error = nullptr) const;
    std::vector<ArtworkReceipt> readArtworkReceipts(const muzaiten::native::Json &items, std::string *error = nullptr) const;
    // appendTo names the preceding accepted result of this live cursor chain.
    muzaiten::native::Json observe(const muzaiten::native::Json &result, std::string *error = nullptr, const std::string &appendTo = {}) const;
    muzaiten::native::Json commit(const std::string &id, const std::string &expectedRevision, const muzaiten::native::Json &items,
                                  std::string *error = nullptr, const std::string &title = {}) const;
    muzaiten::native::Json fork(const std::string &title, const muzaiten::native::Json &items, std::string *error = nullptr,
                                bool captureArtwork = false) const;
    muzaiten::native::Json follow(const std::string &id, const std::string &head, const std::string &observation, std::string *error) const;
    muzaiten::native::Json preserveRemote(const std::string &extension, const std::string &account, std::int64_t generation,
                                          const std::string &service, const ExtensionPlaylistDetail &detail,
                                          std::string *error = nullptr, const std::string &verifiedConnection = {}) const;
    muzaiten::native::Json exportMzt(const std::string &id, const std::string &revision = {}, std::string *error = nullptr,
                                     bool sharing = false, bool includePersonal = false, const std::string &file = {}) const;

private:
    AppPaths::Profile m_profile;
};
