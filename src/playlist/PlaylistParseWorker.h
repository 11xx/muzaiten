#pragma once

#include "native/Signal.h"
#include "playlist/PlaylistImport.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

using PlaylistImportCancellation = std::shared_ptr<std::atomic_bool>;

struct PlaylistImportParseResult {
    std::vector<PlaylistImport::ImportEntry> entries;
    PlaylistImport::ImportHeader header;
    PlaylistImport::Format format = PlaylistImport::Format::Auto;
    std::string error;
};

// Reads files and parses immutable editor snapshots on its owning thread.
class PlaylistParseWorker final {
public:
    PlaylistParseWorker() = default;

    static constexpr std::ptrdiff_t maximumBytes = 4 * 1024 * 1024;
    static constexpr std::ptrdiff_t maximumCharacters = 4 * 1024 * 1024;
    static constexpr std::ptrdiff_t maximumLines = 25000;
    static constexpr std::ptrdiff_t maximumEntries = 10000;
    static std::string limitError();

    // Parses the file's text as the editor shows it, in the format its extension
    // selects (content detection for other extensions).
    void readFile(std::uint64_t generation, const std::string &path,
                  const PlaylistImportCancellation &cancelled);
    // Parses an editor snapshot with content detection.
    void parseText(std::uint64_t generation, const std::string &text,
                   const PlaylistImportCancellation &cancelled);

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    muzaiten::native::Signal<std::uint64_t, std::string, PlaylistImportParseResult, std::string> fileRead;
    muzaiten::native::Signal<std::uint64_t, PlaylistImportParseResult> parsed;

private:
    muzaiten::native::AliveGuard m_alive;
};
