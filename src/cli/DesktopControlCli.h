#pragma once

#include "native/Deadline.h"

#include <string>
#include <vector>

namespace muzaiten::native {
class UnixClientSocket;
}

std::string connectToDesktopOwner(muzaiten::native::UnixClientSocket &socket, const std::string &stateDir,
                                  const muzaiten::native::Deadline &deadline, bool wait);
int forceQuitProfile(const std::string &state, const std::string &generation, int timeout, bool json);
int runDesktopControlCli(const std::string &command, std::vector<std::string> arguments, bool json);
