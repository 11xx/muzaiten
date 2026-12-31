#pragma once

#include "domain/CoreSql.h"

#include <cerrno>
#include <filesystem>
#include <optional>
#include <string_view>
#include <sys/stat.h>

namespace muzaiten::domain::detail {

// Listens are in the paired History, next to the Core store.
class PlayedRecordings {
public:
    explicit PlayedRecordings(const Database &core)
    {
        const auto *path = sqlite3_db_filename(core.get(), "main");
        if (!path || !*path) return;
        const auto file = std::filesystem::path(path).parent_path() / "history.sqlite";
        struct stat info {};
        if (::lstat(file.c_str(), &info) != 0 && errno == ENOENT) return;
        try {
            history.emplace(file, DatabaseAccess::ReadOnly);
            direct.emplace(*history, "SELECT 1 FROM history_listen WHERE recording_id=?1 LIMIT 1");
            linked.emplace(*history, R"(SELECT 1 FROM history_assertion_key k
                JOIN history_head h USING(k) JOIN history_revision v ON v.rid=h.rid
                WHERE k.kind='link' AND k.second='listen-of' AND k.third=?1 AND v.state='accepted' LIMIT 1)");
        } catch (const Failure &) {
            unreadable = true;
        }
    }

    // A History that cannot be read may hold a listen of any recording.
    bool contains(std::string_view recording)
    {
        if (unreadable) return true;
        if (!history) return false;
        try {
            return held(*direct, recording) || held(*linked, recording);
        } catch (const Failure &) {
            unreadable = true;
            return true;
        }
    }

private:
    static bool held(Query &row, std::string_view recording)
    {
        row.bindText(1, recording);
        const bool found = row.next();
        row.reset();
        return found;
    }

    std::optional<Database> history;
    std::optional<Query> direct, linked;
    bool unreadable = false;
};

}
