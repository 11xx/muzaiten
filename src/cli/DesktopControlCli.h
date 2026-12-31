#pragma once

#include "native/Deadline.h"
#include "native/Json.h"

#include <optional>
#include <string>
#include <vector>

namespace muzaiten::native {
class UnixClientSocket;
}

std::string connectToDesktopOwner(muzaiten::native::UnixClientSocket &socket, const std::string &stateDir,
                                  const muzaiten::native::Deadline &deadline, bool wait);
// What a player of this profile says about an upgrade that runs, or about a
// library that stays closed, before it has opened any. Empty otherwise.
std::optional<muzaiten::native::Json> runtimeWithoutLibrary();
int forceQuitProfile(const std::string &state, const std::string &generation, int timeout, bool json);
void printQuitUsage();
int runDesktopControlCli(const std::string &command, std::vector<std::string> arguments, bool json);
