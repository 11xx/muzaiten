#pragma once

#include "domain/DomainCommands.h"

namespace muzaiten::domain {

struct PortableMatch {
    std::string recording;
    std::string other;
    std::string basis;
    bool withdraw = false;
    std::string label;
};

CoreResult<std::vector<PortableMatch>> portableMatches(const CorePath &path, std::string_view recording);
CoreResult<CoreCommand> portableMatchCommand(const CorePath &path, const PortableMatch &match);

}
