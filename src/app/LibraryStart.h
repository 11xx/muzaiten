#pragma once

#include "app/AppPaths.h"
#include "app/StoreGeneration.h"
#include "native/EventLoop.h"
#include "native/Json.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

// What a start of the player does before it opens a library, when Core is asked
// for: it upgrades an older library, creates a new one in an empty profile, and
// selects what opens.
namespace LibraryStart {

struct Options {
    AppPaths::Profile profile;
    // A window waits for this start. A library that has to stay closed is then
    // explained on the socket until the window closes or the listener decides.
    bool window = false;
    // Only look. A library that needs an upgrade is refused.
    bool probe = false;
    // The arguments of this process, to start it again on the older library.
    std::vector<std::string> arguments = {};
    // What the caller's signal guard calls. Set while this start can stop.
    std::function<void()> &onSignal;
};

// The caller owns the profile's instance lock and holds no StoreGeneration.
// The upgrade runs on a thread of its own, which ends before this returns. The
// calling thread runs `loop` meanwhile and answers on the profile's socket.
//
// Empty when the player was asked to quit. `notice` becomes the outcome of an
// upgrade that a listener should read, or stays empty. Throws
// StoreGeneration::Refusal when nothing may open.
std::optional<StoreGeneration> open(muzaiten::native::EventLoop &loop, const Options &options,
    muzaiten::native::Json &notice);

} // namespace LibraryStart
