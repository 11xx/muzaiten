#pragma once

#include "app/StoreGeneration.h"
#include "native/Json.h"

#include <functional>

// The four databases that an upgrade leaves in place, seen from the upgraded
// library. Removing them is the only step that deletes a listener's data, so
// everything uncertain refuses.
namespace OlderDatabases {

// What Settings shows: whether any of the files is there, their size, whether
// they may be removed or why not, and the command that goes back to them.
// Reads no contents. Nothing is ever there beside a library without an adoption.
muzaiten::native::Json status(const StoreGeneration &generation);

// Removes the databases and their SQLite companions, and nothing else. Every
// file first has to hold exactly what the adoption receipt says was converted,
// and the upgraded library has to pass SQLite's checks. A run that was cut off
// can be repeated, because each remaining file proves itself. The caller holds
// the profile's instance lock with the upgraded library open. Throws
// StorePaths::Refusal, with nothing removed unless a removal itself fails.
muzaiten::native::Json remove(const StoreGeneration &generation, const std::function<bool()> &stopped = {});

} // namespace OlderDatabases
