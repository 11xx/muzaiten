#pragma once

#include "app/StoreGeneration.h"
#include "native/Json.h"

#include <functional>
#include <string>
#include <string_view>

// The way back from an adopted library to the older databases, with the changes
// made since the upgrade. Runs offline and owns the profile while it works.
namespace LegacyReturn {

// Returns the public report. A preview writes nothing. Without one, the older
// databases move aside untouched, updated copies take their place and the
// newer library moves whole into the archive. Throws StartupStorage::Failure.
muzaiten::native::Json goBack(const StoreGeneration &generation, bool preview,
    const std::function<bool()> &stopped = {});

// Whether the listener returned to the older library and stays there. An
// automatic upgrade must leave such a profile alone.
bool keepsOlderLibrary(const AppPaths::Profile &profile);

// Whether an exchange provably stopped before its switch. Core stays selected,
// the older databases are not usable, and going back again repairs both. A record
// whose folders were moved proves nothing, so this is false, keepsOlderLibrary
// still answers and completeRecord refuses.
bool interrupted(const AppPaths::Profile &profile);

// Marks a return complete that stopped after its switch, before the profile is
// upgraded again. Throws StartupStorage::Failure, with nothing changed, for a
// pending record whose switch is not proven.
void completeRecord(const AppPaths::Profile &profile);

int runGoBack(const std::vector<std::string> &arguments, bool json, const StoreGeneration &generation,
    const std::function<bool()> &stopped);

// Called after each durable step of the exchange, by name.
using StepHook = std::function<void(std::string_view step)>;
StepHook setStepHookForTesting(StepHook hook);

} // namespace LegacyReturn
