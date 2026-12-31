#pragma once

#include "mpd/MpdTrack.h"
#include "native/Sockets.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

class MpdClient final {
public:
    MpdClient();
    ~MpdClient();

    static bool isReadOnlyCommand(std::string_view command);

    // Optional cancellation flag (owned by the caller). When set true, the
    // blocking connect/read waits return promptly instead of running to their
    // full timeout. The pointed-to flag may live on another thread.
    void setCancelFlag(const std::atomic_bool *cancel)
    {
        m_cancelFlag = cancel;
        m_socket.setCancelFlag(cancel);
    }

    bool connectToServer(std::string_view host, std::uint16_t port, int timeoutMs, std::string *error);
    bool authenticate(std::string_view password, int timeoutMs, std::string *error);
    std::vector<MpdTrack> listAllInfo(std::string *error);
    bool streamListAllInfo(const std::function<bool(MpdTrack)> &receive, std::string *error);
    std::vector<std::string> sentCommands() const;

private:
    // Reads one listing up to its OK. Folder names go to directories when set.
    bool readListing(const std::function<bool(MpdTrack)> &receive, std::vector<std::string> *directories,
                     std::string *error);
    bool streamFolders(const std::function<bool(MpdTrack)> &receive, std::string *error);
    std::optional<std::string> readLine(int timeoutMs, std::string *error);
    bool isCancelled() const { return m_cancelFlag != nullptr && m_cancelFlag->load(); }

    muzaiten::native::TcpClientSocket m_socket;
    std::vector<std::string> m_sentCommands;
    std::string m_host;
    std::string m_password;
    std::uint16_t m_port = 0;
    int m_timeoutMs = 0;
    const std::atomic_bool *m_cancelFlag = nullptr;
};
