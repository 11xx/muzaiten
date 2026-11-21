#include <sqlite3.h>

#include <cstdio>
#include <cstdlib>
#include <string_view>

namespace {

[[noreturn]] void forbidden(const char *table)
{
    std::fprintf(stderr, "Selected control accessed legacy storage: %s\n", table);
    std::_Exit(87);
}

int guard(sqlite3 *db, char **, const sqlite3_api_routines *)
{
    const auto *filename = sqlite3_db_filename(db, "main");
    const std::string_view path = filename ? filename : "";
    if (path.ends_with("/data/history.sqlite")) forbidden("history.sqlite");
    if (!path.ends_with("/library.sqlite")) return SQLITE_OK;
    return sqlite3_set_authorizer(db, [](void *, int action, const char *table, const char *, const char *, const char *) {
        if (action != SQLITE_READ && action != SQLITE_INSERT && action != SQLITE_UPDATE && action != SQLITE_DELETE)
            return SQLITE_OK;
        const std::string_view name = table ? table : "";
        if (name == "tracks" || name == "content_group_pins") forbidden(table);
        return SQLITE_OK;
    }, nullptr);
}

[[gnu::constructor]] void attach()
{
    if (sqlite3_auto_extension(reinterpret_cast<void (*)()>(guard)) != SQLITE_OK)
        std::_Exit(86);
}
}
