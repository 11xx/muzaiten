#pragma once

#include "runtime/LibraryReader.h"
#include "native/EventLoop.h"
#include "native/Signal.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

class LibraryWriter final {
public:
    using Paths = LibraryReader::Paths;
    // The stores a batch uses. Declare every store the batch touches: only a
    // declared store opens a write transaction. An undeclared one is closed to the
    // batch, reads included, and using it fails the batch. An over-declared one
    // queues behind that store's writers.
    enum class Store : std::uint8_t {
        Library = 0x1,
        Playlists = 0x2,
        History = 0x4,
        ScrobbleDelivery = 0x8,
    };

    class StoreMask {
    public:
        constexpr StoreMask() noexcept = default;
        constexpr StoreMask(Store flag) noexcept : m_bits(static_cast<std::uint8_t>(flag)) {}
        constexpr explicit StoreMask(std::uint8_t bits) noexcept : m_bits(bits) {}

        [[nodiscard]] constexpr bool testFlag(Store flag) const noexcept
        {
            return (m_bits & static_cast<std::uint8_t>(flag)) != 0;
        }
        [[nodiscard]] constexpr std::uint8_t bits() const noexcept { return m_bits; }
        [[nodiscard]] constexpr explicit operator bool() const noexcept { return m_bits != 0; }

        constexpr StoreMask &operator|=(StoreMask other) noexcept
        {
            m_bits |= other.m_bits;
            return *this;
        }
        constexpr StoreMask &operator&=(StoreMask other) noexcept
        {
            m_bits &= other.m_bits;
            return *this;
        }
        constexpr bool operator==(const StoreMask &) const noexcept = default;

    private:
        std::uint8_t m_bits = 0;
    };

    struct Stores {
        Database &library;
        PlaylistDatabase &playlists;
        ListenHistoryStore &history;
        ScrobbleDeliveryStore *delivery = nullptr;
    };
    explicit LibraryWriter(Paths paths);
    ~LibraryWriter();

    LibraryWriter(const LibraryWriter &) = delete;
    LibraryWriter &operator=(const LibraryWriter &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    // Accepted edits are serialized and survive the frontend context closing.
    // The callback is lifetime-guarded; committed/writeFailed remain observable.
    // A false batch rolls back all open savepoints. Commits are per file.
    Async::RequestId write(muzaiten::native::AliveToken context, Async::Revision revision, StoreMask stores,
        std::function<bool(Stores &, std::string &)> batch,
        std::function<void(Async::Result<bool>)> done = {});
    Async::RequestId appendPlaylistItems(muzaiten::native::AliveToken context, Async::Revision revision,
        std::int64_t playlistId, std::vector<PlaylistItem> items,
        std::function<void(Async::Result<std::vector<std::int64_t>>)> done = {});
    bool usesSelectedHistory() const { return m_selectedHistory; }
    void supersede(muzaiten::native::AliveToken context, Async::Revision revision);
    void cancel(Async::RequestId request);
    void flush(muzaiten::native::AliveToken context, std::function<void(bool)> done);
    void releaseIdleMemory();
    void stop();

    muzaiten::native::Signal<std::uint64_t, std::string> writeFailed;
    muzaiten::native::Signal<std::uint64_t, std::uint64_t> committed;
    muzaiten::native::Signal<> stopped;

private:
    bool m_selectedHistory;
    muzaiten::native::AliveGuard m_alive;
    class Impl;
    std::unique_ptr<Impl> m_impl;
};

constexpr LibraryWriter::StoreMask operator|(LibraryWriter::Store a, LibraryWriter::Store b) noexcept
{
    return LibraryWriter::StoreMask(
        static_cast<std::uint8_t>(static_cast<std::uint8_t>(a) | static_cast<std::uint8_t>(b)));
}
constexpr LibraryWriter::StoreMask operator|(LibraryWriter::StoreMask a, LibraryWriter::Store b) noexcept
{
    return LibraryWriter::StoreMask(
        static_cast<std::uint8_t>(a.bits() | static_cast<std::uint8_t>(b)));
}
constexpr LibraryWriter::StoreMask operator|(LibraryWriter::Store a, LibraryWriter::StoreMask b) noexcept
{
    return LibraryWriter::StoreMask(
        static_cast<std::uint8_t>(static_cast<std::uint8_t>(a) | b.bits()));
}
constexpr LibraryWriter::StoreMask operator|(LibraryWriter::StoreMask a, LibraryWriter::StoreMask b) noexcept
{
    return LibraryWriter::StoreMask(static_cast<std::uint8_t>(a.bits() | b.bits()));
}
constexpr LibraryWriter::StoreMask operator&(LibraryWriter::StoreMask a, LibraryWriter::Store b) noexcept
{
    return LibraryWriter::StoreMask(
        static_cast<std::uint8_t>(a.bits() & static_cast<std::uint8_t>(b)));
}
