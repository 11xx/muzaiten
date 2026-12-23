#pragma once

#include "NativeSockets.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace nt {

class MpdLoopbackFixture final {
public:
    bool listen()
    {
        server_.onNewConnection([this] {
            peer_ = server_.nextPendingConnection();
            if (!peer_) {
                return;
            }
            peer_->write("OK MPD 0.23.0\n");
            peer_->onReadyRead([this] {
                if (peer_) {
                    commands.append(peer_->readAll());
                }
            });
        });
        return server_.listen();
    }

    void close()
    {
        peer_.reset();
        server_.close();
    }

    [[nodiscard]] std::uint16_t port() const noexcept { return server_.serverPort(); }
    [[nodiscard]] bool hasPeer() const noexcept { return peer_ != nullptr; }
    [[nodiscard]] bool requested() const noexcept { return peer_ != nullptr && commands == "listallinfo\n"; }

    void send(std::string_view response)
    {
        if (peer_) {
            peer_->write(response);
        }
    }

    [[nodiscard]] static std::string listing(std::string_view artist, int count, std::string_view prefix)
    {
        std::string response;
        for (int n = 1; n <= count; ++n) {
            const std::string num = std::to_string(n);
            response += "file: ";
            response += prefix;
            response += '/';
            response += num;
            response += ".flac\nTitle: ";
            response += prefix;
            response += ' ';
            response += num;
            response += "\nArtist: Performer\nAlbumArtist: ";
            response += artist;
            response += "\nAlbum: Imported album\nTrack: ";
            response += num;
            response += "/24\nDisc: 2/3\nDuration: 12.345\nDate: 2024-11-02\n"
                        "MUSICBRAINZ_ARTISTID: 00000000-0000-4000-8000-000000000001\n"
                        "MUSICBRAINZ_ALBUMARTISTID: 00000000-0000-4000-8000-000000000002\n"
                        "MUSICBRAINZ_ALBUMID: 00000000-0000-4000-8000-000000000003\n"
                        "MUSICBRAINZ_TRACKID: 00000000-0000-4000-8000-000000000004\n"
                        "MUSICBRAINZ_RELEASETRACKID: 00000000-0000-4000-8000-000000000005\n";
        }
        return response;
    }

    std::string commands;

private:
    TestTcpServer server_;
    std::unique_ptr<TestSocket> peer_;
};

} // namespace nt
