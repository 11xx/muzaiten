#pragma once

#include <sqlite3.h>

namespace muzaiten::domain::detail {

// Core keeps the bodies of its many small records packed with a dictionary
// that ships with the program. This connection reads the plain bytes through
// temporary views that carry the names of the packed tables, so a query need
// not know. A writer names the table in `main` and packs with mzt_pack().
//
// A packed body starts with 0x01, which no record starts with, because every
// record is a CBOR map or array. Plain bodies stay readable in place.
int installRecordPacking(sqlite3 *connection);

// Creates the views. A connection to a file without the tables stays as it is,
// so whoever creates the tables calls this again afterwards.
int viewPackedRecords(sqlite3 *connection);

// Runs statements that define the schema. An index or trigger on a packed table
// needs the table and not its view, so the view steps aside meanwhile.
int defineSchema(sqlite3 *connection, const char *statements);

} // namespace muzaiten::domain::detail
