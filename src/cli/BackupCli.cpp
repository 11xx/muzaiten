#include "cli/BackupCli.h"

#include "app/ProfileBackup.h"
#include "app/StoreGeneration.h"
#include "native/Json.h"

#include <csignal>
#include <cstdio>
#include <format>

namespace {

using muzaiten::native::Json;
namespace nj = muzaiten::native;

volatile std::sig_atomic_t interrupted = 0;

int fail(const std::string &message, bool json)
{
    if (json) std::printf("%s\n", nj::dumpJsonSafe(Json{{"ok", false}, {"error", message}}).c_str());
    else std::fprintf(stderr, "muzaiten: %s\n", message.c_str());
    return 1;
}

std::string listOf(const std::vector<std::string> &names)
{
    std::string text;
    for (const auto &name : names) text += std::format("{}{}", text.empty() ? "" : "; ", name);
    return text;
}

} // namespace

int runBackupCli(std::vector<std::string> arguments, bool json)
{
    if (arguments.size() != 2 || (arguments[0] != "create" && arguments[0] != "verify" && arguments[0] != "restore")) {
        std::fprintf(stderr, "Usage: muzaiten backup create FOLDER | verify BACKUP | restore BACKUP\n");
        return 2;
    }
    const std::filesystem::path path(arguments[1]);
    try {
        if (arguments[0] == "verify") {
            const auto manifest = ProfileBackup::verify(path);
            if (!manifest) return fail(manifest.error(), json);
            if (json) std::printf("%s\n", nj::dumpJsonSafe(Json{{"ok", true}, {"manifest", *manifest}}).c_str());
            else std::printf("Every file matches. Made %s.\n", nj::getString(*manifest, "created_at").c_str());
            return 0;
        }
        const auto generation = StoreGeneration::process();
        if (arguments[0] == "create") {
            std::signal(SIGINT, [](int) { interrupted = 1; });
            std::signal(SIGTERM, [](int) { interrupted = 1; });
            const auto created = ProfileBackup::create(generation, path, [] { return interrupted != 0; });
            if (!created) return fail(created.error(), json);
            if (json) {
                Json missing = Json::array();
                for (const auto &name : ProfileBackup::notIncluded()) missing.push_back(name);
                std::printf("%s\n", nj::dumpJsonSafe(Json{
                    {"ok", true},
                    {"folder", created->folder.string()},
                    {"bytes", static_cast<std::int64_t>(created->bytes)},
                    {"writers_held_us", static_cast<std::int64_t>(created->writersHeld.count())},
                    {"contains_sign_ins", created->containsSignIns},
                    {"not_included", std::move(missing)},
                }).c_str());
                return 0;
            }
            std::printf("Backed up to %s\nNot included: %s.\n", created->folder.c_str(),
                listOf(ProfileBackup::notIncluded()).c_str());
            if (created->containsSignIns)
                std::printf("It holds a sign-in for a listening service. Keep it private.\n");
            return 0;
        }
        const auto restored = ProfileBackup::restore(path, generation.profile());
        if (!restored) return fail(restored.error(), json);
        if (json) {
            std::printf("%s\n", nj::dumpJsonSafe(Json{
                {"ok", true},
                {"created_at", restored->createdAt},
                {"files", static_cast<std::int64_t>(restored->files)},
                {"waiting_listens", restored->waitingListens},
                {"sending_listens", false},
            }).c_str());
            return 0;
        }
        std::printf("Restored the backup made %s.\n", restored->createdAt.c_str());
        std::printf("Sending listens is off. %lld were waiting when the backup was made, and the services may have them already.\n",
            static_cast<long long>(restored->waitingListens));
        return 0;
    } catch (const StoreGeneration::Refusal &refusal) {
        return fail(refusal.what(), json);
    }
}
