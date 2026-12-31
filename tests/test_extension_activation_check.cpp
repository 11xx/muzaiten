#include "db/SettingsMirror.h"
#include "db/SettingsStore.h"
#include "extensions/ExtensionActivationCheck.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionManifest.h"
#include "extensions/ExtensionReleaseStore.h"
#include "native/Json.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <sys/utsname.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;
namespace nj = muzaiten::native;

std::string machineArch()
{
    struct utsname uts {};
    if (::uname(&uts) == 0) return uts.machine;
    return "x86_64";
}

bool writeFile(const fs::path &path, std::string_view data, bool executable = false)
{
    std::error_code ec;
    if (path.has_parent_path()) fs::create_directories(path.parent_path(), ec);
    if (!nt::writeFile(path, data)) return false;
    const auto perms = executable
        ? (fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec)
        : (fs::perms::owner_read | fs::perms::owner_write);
    fs::permissions(path, perms, fs::perm_options::replace, ec);
    return !ec;
}

std::string makeUstarArchive(const std::vector<std::pair<std::string, std::string>> &entries)
{
    std::string out;
    for (const auto &[name, body] : entries) {
        std::string header(512, '\0');
        assert(name.size() <= 100);
        std::memcpy(header.data(), name.data(), name.size());
        std::memcpy(header.data() + 100, "0000700", 7);
        std::memcpy(header.data() + 108, "0000000", 7);
        std::memcpy(header.data() + 116, "0000000", 7);
        char sizeOct[24]{};
        std::snprintf(sizeOct, sizeof(sizeOct), "%011llo", static_cast<unsigned long long>(body.size()));
        std::memcpy(header.data() + 124, sizeOct, 11);
        std::memcpy(header.data() + 136, "00000000000", 11);
        std::memset(header.data() + 148, ' ', 8);
        header[156] = '0';
        std::memcpy(header.data() + 257, "ustar", 6);
        header[263] = '0';
        header[264] = '0';

        unsigned int sum = 0;
        for (const char ch : header) sum += static_cast<unsigned char>(ch);
        char cksum[16]{};
        std::snprintf(cksum, sizeof(cksum), "%06o", sum);
        std::memcpy(header.data() + 148, cksum, 6);
        header[154] = '\0';
        header[155] = ' ';

        out.append(header);
        out.append(body);
        const std::size_t rem = body.size() % 512;
        if (rem != 0) out.append(512 - rem, '\0');
    }
    out.append(1024, '\0');
    return out;
}

struct ArchivePair {
    fs::path archivePath;
    fs::path metadataPath;
    std::string metadataDigest;
};

ArchivePair writeUnsignedRelease(const fs::path &dir, const std::string &id, const std::string &version,
                                 const std::vector<std::pair<std::string, std::string>> &files)
{
    const std::string tarData = makeUstarArchive(files);
    nj::Json fileHashes = nj::Json::object();
    for (const auto &[name, body] : files) {
        fileHashes[name] = nt::sha256Hex(body);
    }
    const nj::Json meta{
        {"format", "muzaiten-release/1"},
        {"id", id},
        {"version", version},
        {"trust", "unsigned"},
        {"architecture", machineArch()},
        {"minimum_muzaiten", "1"},
        {"published", "2026-01-01T00:00:00Z"},
        {"sha256", nt::sha256Hex(tarData)},
        {"files", fileHashes},
    };
    const std::string metaBytes = meta.dump();
    const fs::path stem = dir / (id + "-" + version + ".tar");
    const fs::path metaPath = fs::path(stem.string() + ".json");
    if (!writeFile(stem, tarData) || !writeFile(metaPath, metaBytes)) return {};
    return {stem, metaPath, nt::sha256Hex(metaBytes)};
}

class HostFixture {
public:
    nt::TempDir temp{"muzaiten-act-check-"};
    ExtensionHost::Paths paths;
    ExtensionHost::Timing timing;
    std::unique_ptr<SettingsStore> settings;
    std::unique_ptr<ExtensionHost> host;

    HostFixture()
    {
        paths.manifestDirs = {temp.filePath("manifests").string()};
        paths.managedRoot = temp.filePath("managed").string();
        paths.dataRoot = temp.filePath("data").string();
        paths.stateRoot = temp.filePath("state").string();
        paths.cacheRoot = temp.filePath("cache").string();
        paths.outboxPath = temp.filePath("extensions.sqlite").string();
        std::error_code ec;
        fs::create_directories(paths.manifestDirs.front(), ec);
        fs::create_directories(paths.managedRoot, ec);
    }

    ~HostFixture()
    {
        close();
        closeSettings();
    }

    bool start()
    {
        if (!settings) settings = std::make_unique<SettingsStore>(temp.filePath("settings.sqlite").string());
        if (!settings->isOpen()) return false;
        host = std::make_unique<ExtensionHost>(paths, *settings, timing);
        return nt::waitFor([this] {
            return nj::getBool(host->handleIpc("extensions-status", nj::Json::object()), "storage_ready");
        }, 5000);
    }

    bool close()
    {
        if (!host) return true;
        bool closed = false;
        host->shutdown(std::chrono::milliseconds(2000), [&](bool) { closed = true; });
        const bool ok = nt::waitFor([&] { return closed; }, 5000);
        host.reset();
        return ok;
    }

    bool closeSettings()
    {
        bool ok = true;
        if (settings && settings->mirror()) {
            auto mirror = settings->mirror();
            std::optional<bool> flushed;
            mirror->flush({}, [&](bool result) { flushed = result; });
            ok = nt::waitFor([&] { return flushed.has_value(); }, 5000) && flushed.value_or(false);

            bool stopped = false;
            auto stopConn = mirror->stopped.connectScoped([&] { stopped = true; });
            mirror->stop();
            ok = nt::waitFor([&] { return stopped; }, 5000) && ok;
        }
        settings.reset();
        return ok;
    }

    nj::Json installLocal(const fs::path &archivePath, nj::Json extra = nj::Json::object())
    {
        extra["archive"] = archivePath.string();
        extra["confirm_unsigned"] = true;
        std::optional<nj::Json> reply;
        host->releaseCommand("install", extra, [&](nj::Json res) { reply = std::move(res); });
        if (!nt::waitFor([&] { return reply.has_value(); }, 5000)) {
            return nj::Json{{"ok", false}, {"error", "timeout"}};
        }
        return *reply;
    }

    std::optional<ExtensionStatus> status(const std::string &id) const
    {
        for (const auto &ext : host->extensions()) {
            if (ext.id == id) return ext;
        }
        return std::nullopt;
    }
};

std::string shellHelperScript()
{
    return
        "#!/bin/sh\n"
        "if [ \"$1\" = \"self-check\" ]; then\n"
        "    marker=\"$2\"\n"
        "    mode_file=\"$3\"\n"
        "    printf 'ran\\n' >> \"$marker\"\n"
        "    mode=$(cat \"$mode_file\" 2>/dev/null || echo ok)\n"
        "    case \"$mode\" in\n"
        "        ok) printf '{\"v\":1,\"status\":\"ok\",\"reason\":\"ok\",\"player_revision\":\"rev01\"}\\n'; exit 0 ;;\n"
        "        fail) printf '{\"v\":1,\"status\":\"failed\",\"reason\":\"player_js_unsupported\"}\\n'; exit 1 ;;\n"
        "        defer) printf '{\"v\":1,\"status\":\"deferred\",\"reason\":\"offline\"}\\n'; exit 75 ;;\n"
        "        timeout) sleep 10; exit 0 ;;\n"
        "    esac\n"
        "fi\n"
        "IFS= read -r _line || exit 1\n"
        "if [ \"$1\" = \"bad-hello\" ]; then\n"
        "    printf '{\"v\":1,\"type\":\"hello\",\"protocol_version\":1,\"extension\":{\"id\":\"example.solver\",\"version\":\"wrong\"},\"capabilities\":[]}\\n'\n"
        "    exit 0\n"
        "fi\n"
        "printf '{\"v\":1,\"type\":\"hello\",\"protocol_version\":1,\"extension\":{\"id\":\"example.solver\",\"version\":\"%s\"},\"capabilities\":[]}\\n' \"$1\"\n"
        "while IFS= read -r _msg; do :; done\n";
}

} // namespace

class ExtensionActivationCheckTest final {
public:
    NT_SUITE(ExtensionActivationCheckTest)
    NT_CASE(manifestValidation)
    NT_CASE(runnerProtocolAndIsolation)
    NT_CASE(siblingTamperDetection)
    NT_CASE(hostLifecycleAndManualRollback)
    NT_CASE(declinedOptionalCapabilityIsNotNewAgain)
    NT_CASE(unseenCapabilityStillNeedsReview)
    NT_CASE(installsBelowSymlinkedDataFolder)
    NT_CASE(quittingDuringLaunchCheckLeavesReleaseUsable)
    NT_END_SUITE()

    void manifestValidation()
{
    nt::TempDir dir("muzaiten-act-manifest-");
    NT_VERIFY(dir.isValid());
    const fs::path bin = dir.filePath("helper");
    NT_VERIFY(writeFile(bin, "#!/bin/sh\nexit 0\n", true));

    auto readWith = [&](const std::optional<nj::Json> &activationCheckVal, bool includeFeature = true) {
        nj::Json obj{
            {"manifest_version", 1},
            {"id", "example.check"},
            {"name", "Check Fixture"},
            {"version", "1.0.0"},
            {"executable", bin.string()},
            {"protocol_versions", nj::Json::array({1})},
            {"capabilities", nj::Json::array()},
        };
        if (includeFeature) obj["requires_features"] = nj::Json::array({"activation-check"});
        if (activationCheckVal.has_value()) obj["activation_check"] = *activationCheckVal;
        const fs::path path = dir.filePath("example.check.extension.json");
        if (!writeFile(path, obj.dump())) return ExtensionManifest{};
        return ExtensionManifestReader::read(path.string(), {});
    };

    // Omitted activation_check is valid with declared == false.
    {
        const auto m = readWith(std::nullopt);
        NT_VERIFY(m.valid);
        NT_VERIFY(!m.activationCheck.declared);
        NT_VERIFY(std::ranges::find(m.negotiatedFeatures, std::string_view("activation-check")) != m.negotiatedFeatures.end());
    }

    // Valid defaults (timeout_ms defaults to 15000, requires_network to false).
    {
        const auto m = readWith(nj::Json{
            {"mode", "command"},
            {"args", nj::Json::array({"self-check", "--json"})},
        });
        NT_VERIFY(m.valid);
        NT_VERIFY(m.activationCheck.declared);
        NT_COMPARE(m.activationCheck.arguments, (std::vector<std::string>{"self-check", "--json"}));
        NT_COMPARE(m.activationCheck.timeoutMs, 15000);
        NT_COMPARE(m.activationCheck.requiresNetwork, false);
    }

    // Valid explicit bounds.
    {
        const auto m = readWith(nj::Json{
            {"mode", "command"},
            {"args", nj::Json::array({"check"})},
            {"timeout_ms", 1000},
            {"requires_network", true},
        });
        NT_VERIFY(m.valid);
        NT_COMPARE(m.activationCheck.timeoutMs, 1000);
        NT_COMPARE(m.activationCheck.requiresNetwork, true);
    }
    {
        const auto m = readWith(nj::Json{
            {"mode", "command"},
            {"args", nj::Json::array({"check"})},
            {"timeout_ms", 20000},
        });
        NT_VERIFY(m.valid);
        NT_COMPARE(m.activationCheck.timeoutMs, 20000);
    }

    // Invalid shapes and bounds.
    NT_VERIFY(!readWith(nj::Json(true)).valid);
    NT_VERIFY(!readWith(nj::Json{{"mode", "rpc"}, {"args", nj::Json::array({"a"})}}).valid);
    NT_VERIFY(!readWith(nj::Json{{"mode", "command"}, {"args", nj::Json::array({"a"})}, {"extra", 1}}).valid);
    NT_VERIFY(!readWith(nj::Json{{"mode", "command"}, {"args", nj::Json::array()}}).valid);
    nj::Json tooManyArgs = nj::Json::array();
    for (int i = 0; i < 17; ++i) tooManyArgs.push_back("x");
    NT_VERIFY(!readWith(nj::Json{{"mode", "command"}, {"args", tooManyArgs}}).valid);
    NT_VERIFY(!readWith(nj::Json{{"mode", "command"}, {"args", nj::Json::array({""})}}).valid);
    NT_VERIFY(!readWith(nj::Json{{"mode", "command"}, {"args", nj::Json::array({std::string(257, 'a')})}}).valid);
    NT_VERIFY(!readWith(nj::Json{{"mode", "command"}, {"args", nj::Json::array({"bad\narg"})}}).valid);
    NT_VERIFY(!readWith(nj::Json{{"mode", "command"}, {"args", nj::Json::array({"bad\rarg"})}}).valid);
    NT_VERIFY(!readWith(nj::Json{{"mode", "command"}, {"args", nj::Json::array({123})}}).valid);
    NT_VERIFY(!readWith(nj::Json{{"mode", "command"}, {"args", nj::Json::array({"a"})}, {"timeout_ms", 999}}).valid);
    NT_VERIFY(!readWith(nj::Json{{"mode", "command"}, {"args", nj::Json::array({"a"})}, {"timeout_ms", 20001}}).valid);
    NT_VERIFY(!readWith(nj::Json{{"mode", "command"}, {"args", nj::Json::array({"a"})}, {"timeout_ms", 1500.5}}).valid);
    NT_VERIFY(!readWith(nj::Json{{"mode", "command"}, {"args", nj::Json::array({"a"})}, {"timeout_ms", "2000"}}).valid);
    NT_VERIFY(!readWith(nj::Json{{"mode", "command"}, {"args", nj::Json::array({"a"})}, {"requires_network", 1}}).valid);
}

    void runnerProtocolAndIsolation()
{
    // Strict v1 JSON + exit-code agreement tests.
    {
        using ES = ExtensionActivationCheckRunner::ExitStatus;
        const auto ok = ExtensionActivationCheckRunner::parseOutput(
            0, ES::Normal, R"({"v":1,"status":"ok","reason":"ok","player_revision":"05692067"})");
        NT_COMPARE(ok.outcome, ExtensionActivationCheckResult::Outcome::Passed);
        NT_COMPARE(ok.playerRevision, std::string("05692067"));

        const auto badExit0 = ExtensionActivationCheckRunner::parseOutput(
            0, ES::Normal, R"({"v":1,"status":"failed","reason":"broken"})");
        NT_COMPARE(badExit0.outcome, ExtensionActivationCheckResult::Outcome::Failed);
        NT_COMPARE(badExit0.rollbackReason, std::string("self_check_protocol_error"));

        const auto deferred = ExtensionActivationCheckRunner::parseOutput(
            75, ES::Normal, R"({"v":1,"status":"deferred","reason":"http_timeout"})");
        NT_COMPARE(deferred.outcome, ExtensionActivationCheckResult::Outcome::Deferred);
        NT_COMPARE(deferred.reason, std::string("http_timeout"));

        const auto badDeferredReason = ExtensionActivationCheckRunner::parseOutput(
            75, ES::Normal, R"({"v":1,"status":"deferred","reason":"synthetic_failed"})");
        NT_COMPARE(badDeferredReason.outcome, ExtensionActivationCheckResult::Outcome::Failed);
        NT_COMPARE(badDeferredReason.rollbackReason, std::string("self_check_protocol_error"));

        const auto deferredWrongExit = ExtensionActivationCheckRunner::parseOutput(
            1, ES::Normal, R"({"v":1,"status":"deferred","reason":"offline"})");
        NT_COMPARE(deferredWrongExit.outcome, ExtensionActivationCheckResult::Outcome::Failed);
        NT_COMPARE(deferredWrongExit.rollbackReason, std::string("self_check_protocol_error"));

        const auto failed = ExtensionActivationCheckRunner::parseOutput(
            1, ES::Normal, R"({"v":1,"status":"failed","reason":"player_js_unsupported"})");
        NT_COMPARE(failed.outcome, ExtensionActivationCheckResult::Outcome::Failed);
        NT_COMPARE(failed.rollbackReason, std::string("self_check_player_js_unsupported"));

        const auto badVersion = ExtensionActivationCheckRunner::parseOutput(
            0, ES::Normal, R"({"v":2,"status":"ok","reason":"ok"})");
        NT_COMPARE(badVersion.rollbackReason, std::string("self_check_protocol_error"));

        const auto badReasonChars = ExtensionActivationCheckRunner::parseOutput(
            1, ES::Normal, R"({"v":1,"status":"failed","reason":"bad/reason"})");
        NT_COMPARE(badReasonChars.rollbackReason, std::string("self_check_protocol_error"));

        const auto invalidUtf8 = ExtensionActivationCheckRunner::parseOutput(
            0, ES::Normal, std::string("\xff\xfe", 2));
        NT_COMPARE(invalidUtf8.rollbackReason, std::string("self_check_protocol_error"));

        const auto crashed = ExtensionActivationCheckRunner::parseOutput(11, ES::Crashed, {});
        NT_COMPARE(crashed.outcome, ExtensionActivationCheckResult::Outcome::Failed);
        NT_COMPARE(crashed.rollbackReason, std::string("self_check_crashed"));
    }

    nt::TempDir dir("muzaiten-act-runner-");
    NT_VERIFY(dir.isValid());
    const fs::path script = dir.filePath("probe.sh");
    NT_VERIFY(writeFile(script,
        "#!/bin/sh\n"
        "case \"$1\" in\n"
        "  env)\n"
        "    printf 'secret-stderr-noise\\n' >&2\n"
        "    if [ -n \"$MUZAITEN_TEST_SENTINEL\" ] || [ -n \"$DBUS_SESSION_BUS_ADDRESS\" ] || "
        "[ -n \"$WAYLAND_DISPLAY\" ] || [ -n \"$DISPLAY\" ] || [ -n \"$MUZAITEN_STATE_ROOT\" ] || "
        "[ -n \"$HTTP_PROXY\" ] || [ -n \"$HTTPS_PROXY\" ]; then\n"
        "      printf '{\"v\":1,\"status\":\"failed\",\"reason\":\"env_leaked\"}\\n'; exit 1\n"
        "    fi\n"
        "    if [ \"$(pwd)\" != \"$MUZAITEN_EXTENSION_DATA_DIR\" ]; then\n"
        "      printf '{\"v\":1,\"status\":\"failed\",\"reason\":\"bad_cwd\"}\\n'; exit 1\n"
        "    fi\n"
        "    printf '%s' \"$HOME\" > \"$2\"\n"
        "    printf '{\"v\":1,\"status\":\"ok\",\"reason\":\"ok\"}\\n'; exit 0\n"
        "    ;;\n"
        "  crash)\n"
        "    kill -KILL $$\n"
        "    ;;\n"
        "  overflow)\n"
        "    printf '%70000s' ''\n"
        "    exit 0\n"
        "    ;;\n"
        "  hang)\n"
        "    sleep 30 &\n"
        "    echo $! > \"$2\"\n"
        "    wait\n"
        "    ;;\n"
        "  stray_child)\n"
        "    sleep 30 >/dev/null 2>&1 </dev/null &\n"
        "    echo $! > \"$2\"\n"
        "    printf '{\"v\":1,\"status\":\"ok\",\"reason\":\"ok\"}\\n'\n"
        "    exit 0\n"
        "    ;;\n"
        "esac\n", true));

    auto runCheck = [&](const std::vector<std::string> &args, int timeoutOverrideMs = 0)
        -> std::optional<ExtensionActivationCheckResult> {
        ExtensionActivationCheckRunner runner;
        ExtensionActivationCheck spec{true, args, 15000, false};
        std::optional<ExtensionActivationCheckResult> out;
        runner.start(script.string(), spec, timeoutOverrideMs, [&](ExtensionActivationCheckResult r) {
            out = std::move(r);
        });
        (void)nt::waitFor([&] { return out.has_value(); }, 5000);
        return out;
    };

    // Isolation, scrubbed env, cwd, and temp dir cleanup.
    {
        nt::ScopedEnv sentinelEnv("MUZAITEN_TEST_SENTINEL", "must-not-leak");
        nt::ScopedEnv proxyEnv("HTTP_PROXY", "http://127.0.0.1:9");
        const fs::path homeRecord = dir.filePath("home-path.txt");
        const auto res = runCheck({"env", homeRecord.string()});
        NT_VERIFY(res.has_value());
        NT_COMPARE(res->outcome, ExtensionActivationCheckResult::Outcome::Passed);
        const auto childHome = nt::readFile(homeRecord);
        NT_VERIFY(childHome.has_value() && !childHome->empty());
        NT_VERIFY(!nt::fileExists(*childHome));
    }

    // Crash via signal.
    {
        const auto res = runCheck({"crash"});
        NT_VERIFY(res.has_value());
        NT_COMPARE(res->outcome, ExtensionActivationCheckResult::Outcome::Failed);
        NT_COMPARE(res->rollbackReason, std::string("self_check_crashed"));
    }

    // >64 KiB stdout cap kills process and returns protocol_error.
    {
        const auto res = runCheck({"overflow"});
        NT_VERIFY(res.has_value());
        NT_COMPARE(res->outcome, ExtensionActivationCheckResult::Outcome::Failed);
        NT_COMPARE(res->rollbackReason, std::string("self_check_protocol_error"));
    }

    auto readPid = [](const fs::path &pidFile) -> pid_t {
        const auto text = nt::readFile(pidFile);
        if (!text) return -1;
        try {
            return static_cast<pid_t>(std::stoll(*text));
        } catch (...) {
            return -1;
        }
    };

    // Timeout kills entire process group including background grandchild.
    {
        const fs::path pidFile = dir.filePath("child.pid");
        const auto res = runCheck({"hang", pidFile.string()}, 100);
        NT_VERIFY(res.has_value());
        NT_COMPARE(res->outcome, ExtensionActivationCheckResult::Outcome::Failed);
        NT_COMPARE(res->rollbackReason, std::string("self_check_timeout"));
        const pid_t grandchild = readPid(pidFile);
        NT_VERIFY(grandchild > 0);
        bool dead = false;
        for (int attempt = 0; attempt < 250; ++attempt) {
            if (::kill(grandchild, 0) != 0 && errno == ESRCH) {
                dead = true;
                break;
            }
            ::usleep(2000);
        }
        NT_VERIFY(dead);
    }

    // Normal exit also kills the child process group so stray background grandchildren cannot linger.
    {
        const fs::path pidFile = dir.filePath("stray-child.pid");
        const auto res = runCheck({"stray_child", pidFile.string()});
        NT_VERIFY(res.has_value());
        NT_COMPARE(res->outcome, ExtensionActivationCheckResult::Outcome::Passed);
        const pid_t grandchild = readPid(pidFile);
        NT_VERIFY(grandchild > 0);
        bool dead = false;
        for (int attempt = 0; attempt < 250; ++attempt) {
            if (::kill(grandchild, 0) != 0 && errno == ESRCH) {
                dead = true;
                break;
            }
            ::usleep(2000);
        }
        NT_VERIFY(dead);
    }
}

    void siblingTamperDetection()
{
    HostFixture fx;
    const std::string ext = "example.tamper";
    const std::string versionDirName = "1-0123456789abcdef0123456789abcdef";
    const fs::path versionDir = fs::path(fx.paths.managedRoot) / ext / versionDirName;

    const std::string helperBytes = shellHelperScript();
    const std::string siblingBytes = "export const solver = 1;\n";
    const std::string manifestBytes = nj::Json{
        {"manifest_version", 1},
        {"id", ext},
        {"name", "Tamper Fixture"},
        {"version", "1"},
        {"executable", "helper"},
        {"args", nj::Json::array({"1"})},
        {"protocol_versions", nj::Json::array({1})},
        {"capabilities", nj::Json::array()},
    }.dump();

    NT_VERIFY(writeFile(versionDir / (ext + ".extension.json"), manifestBytes));
    NT_VERIFY(writeFile(versionDir / "helper", helperBytes, true));
    NT_VERIFY(writeFile(versionDir / "solver.js", siblingBytes));

    const std::string metaBytes = nj::Json{
        {"format", "muzaiten-release/1"},
        {"id", ext},
        {"version", "1"},
        {"trust", "unsigned"},
        {"architecture", machineArch()},
        {"minimum_muzaiten", "1"},
        {"published", "2026-01-01T00:00:00Z"},
        {"sha256", std::string(64, '0')},
        {"files", nj::Json{
            {ext + ".extension.json", nt::sha256Hex(manifestBytes)},
            {"helper", nt::sha256Hex(helperBytes)},
            {"solver.js", nt::sha256Hex(siblingBytes)},
        }},
    }.dump();
    NT_VERIFY(writeFile(versionDir / ".release/metadata.json", metaBytes));

    const auto manifest = ExtensionManifestReader::read((versionDir / (ext + ".extension.json")).string(), {});
    NT_VERIFY(manifest.valid);

    const nj::Json record{
        {"version", "1"},
        {"directory", versionDirName},
        {"installed_digest", nt::sha256Hex(metaBytes)},
        {"approved_files", manifest.fingerprint},
        {"highest", "1"},
        {"highest_digest", nt::sha256Hex(metaBytes)},
        {"trust", "unsigned"},
    };
    NT_VERIFY(writeFile(fs::path(fx.paths.managedRoot) / ext / "active.json", record.dump()));

    ExtensionReleaseStore store(fx.paths.managedRoot);
    NT_VERIFY(store.verifyManagedFiles(ext, record));

    // Intact release files with a different approved fingerprint accept an explicit approval.
    const fs::path activePath = fs::path(fx.paths.managedRoot) / ext / "active.json";
    const std::string earlier(64, 'a');
    auto earlierRecord = record;
    earlierRecord["approved_files"] = earlier;
    NT_VERIFY(writeFile(activePath, earlierRecord.dump()));
    fx.settings = std::make_unique<SettingsStore>(fx.temp.filePath("settings.sqlite").string());
    NT_VERIFY(fx.settings->setSetting("extensions/approval/" + ext, earlier));
    NT_VERIFY(fx.start());
    const auto state = [&] {
        for (const auto &status : fx.host->extensions())
            if (status.id == ext) return status.state;
        return ExtensionStatus::State::Refused;
    };
    NT_COMPARE(state(), ExtensionStatus::State::NeedsApproval);
    std::optional<std::string> problem;
    fx.host->approveUpdate(ext, {}, [&](bool ok, std::string message) { problem = ok ? std::string{} : message; });
    NT_VERIFY(nt::waitFor([&] { return problem.has_value(); }, 5000));
    NT_COMPARE(*problem, std::string{});
    NT_COMPARE(nj::parseJsonObject(nt::readFile(activePath).value_or(std::string{})).value_or(nj::Json{}).dump(), record.dump());
    NT_VERIFY(fx.close());
    NT_VERIFY(fx.start());
    NT_COMPARE(state(), ExtensionStatus::State::Stopped);
    NT_VERIFY(fx.close());

    // Modify sibling file bytes -> verifyManagedFiles rejects and ExtensionHost refuses enable.
    const fs::path siblingPath = versionDir / "solver.js";
    NT_VERIFY(writeFile(siblingPath, "export const solver = 999;\n"));
    NT_VERIFY(!store.verifyManagedFiles(ext, record));

    NT_VERIFY(fx.start());
    NT_VERIFY(!fx.host->setEnabled(ext, true));
    NT_VERIFY(fx.host->lastError().contains("Managed files changed"));

    // Replace sibling with symlink to identical bytes -> O_NOFOLLOW still rejects.
    const fs::path externalCopy = fx.temp.filePath("outside.js");
    NT_VERIFY(writeFile(externalCopy, siblingBytes));
    std::error_code ec;
    NT_VERIFY(fs::remove(siblingPath, ec) && !ec);
    fs::create_symlink(externalCopy, siblingPath, ec);
    NT_VERIFY(!ec);
    NT_VERIFY(!store.verifyManagedFiles(ext, record));

    // Restore regular file, tamper with .release/metadata.json -> installed_digest rejects.
    NT_VERIFY(fs::remove(siblingPath, ec) && !ec);
    NT_VERIFY(writeFile(siblingPath, siblingBytes));
    NT_VERIFY(store.verifyManagedFiles(ext, record));

    // Unlisted extra file in version directory is rejected.
    const fs::path extraFile = versionDir / "sitecustomize.py";
    NT_VERIFY(writeFile(extraFile, "print('shadow')\n"));
    NT_VERIFY(!store.verifyManagedFiles(ext, record));
    NT_VERIFY(fs::remove(extraFile, ec) && !ec);
    NT_VERIFY(store.verifyManagedFiles(ext, record));

    // Unlisted extra file in .release directory is rejected.
    const fs::path extraReceipt = versionDir / ".release/extra.txt";
    NT_VERIFY(writeFile(extraReceipt, "unexpected\n"));
    NT_VERIFY(!store.verifyManagedFiles(ext, record));
    NT_VERIFY(fs::remove(extraReceipt, ec) && !ec);
    NT_VERIFY(store.verifyManagedFiles(ext, record));

    // Unlisted extra subdirectory in version directory is rejected.
    const fs::path extraDir = versionDir / "extra_dir";
    NT_VERIFY(fs::create_directories(extraDir, ec) && !ec);
    NT_VERIFY(!store.verifyManagedFiles(ext, record));
    NT_VERIFY(fs::remove(extraDir, ec) && !ec);
    NT_VERIFY(store.verifyManagedFiles(ext, record));

    NT_VERIFY(writeFile(versionDir / ".release/metadata.json", metaBytes + " "));
    NT_VERIFY(!store.verifyManagedFiles(ext, record));
}

    void hostLifecycleAndManualRollback()
{
    HostFixture fx;
    fx.timing.launchProbationMs = 800;
    NT_VERIFY(fx.start());

    const std::string ext = "example.solver";
    const fs::path archiveDir = fx.temp.filePath("archives");
    const fs::path markerPath = fx.temp.filePath("self-check.marker");
    const fs::path modePath = fx.temp.filePath("self-check.mode");
    NT_VERIFY(writeFile(modePath, "ok"));

    auto buildRelease = [&](const std::string &version, const std::string &helloArg) {
        const nj::Json manifest{
            {"manifest_version", 1},
            {"id", ext},
            {"name", "Solver Fixture"},
            {"version", version},
            {"executable", "helper"},
            {"args", nj::Json::array({helloArg})},
            {"protocol_versions", nj::Json::array({1})},
            {"optional_features", nj::Json::array({"activation-check"})},
            {"activation_check", nj::Json{
                {"mode", "command"},
                {"args", nj::Json::array({"self-check", markerPath.string(), modePath.string()})},
                {"timeout_ms", 5000},
                {"requires_network", true},
            }},
            {"capabilities", nj::Json::array()},
        };
        return writeUnsignedRelease(archiveDir, ext, version, {
            {ext + ".extension.json", manifest.dump()},
            {"helper", shellHelperScript()},
            {"solver.js", "const v = " + version + ";\n"},
        });
    };

    auto activeJson = [&]() -> nj::Json {
        const auto text = nt::readFile(fs::path(fx.paths.managedRoot) / ext / "active.json");
        if (!text) return nj::Json::object();
        const auto parsed = nj::parseJson(*text);
        return (parsed && parsed->is_object()) ? *parsed : nj::Json::object();
    };

    // 1. Fresh unapproved install NEVER executes the candidate binary.
    const auto v1 = buildRelease("1", "1");
    const auto r1 = fx.installLocal(v1.archivePath);
    NT_VERIFY2(nj::getBool(r1, "ok"), r1.dump());
    NT_VERIFY(!nt::fileExists(markerPath));
    NT_COMPARE(nj::getString(activeJson(), "version"), std::string("1"));
    const auto st1 = fx.status(ext);
    NT_VERIFY(st1.has_value());
    NT_COMPARE(st1->state, ExtensionStatus::State::Disabled);

    // Enable v1 so subsequent upgrades trigger Stage 1 + Stage 2.
    NT_VERIFY2(fx.host->setEnabled(ext, true), fx.host->lastError());
    NT_COMPARE(nj::getString(activeJson(), "version"), std::string("1"));

    // 2. Stage 1 fail keeps LKG v1, sets failed_version & rollback_reason, cleans up staged dir.
    NT_VERIFY(writeFile(modePath, "fail"));
    const auto v2 = buildRelease("2", "2");
    const auto r2 = fx.installLocal(v2.archivePath);
    NT_VERIFY(!nj::getBool(r2, "ok"));
    NT_VERIFY(nj::getString(r2, "error").contains("self_check_player_js_unsupported"));
    NT_VERIFY(nt::fileExists(markerPath));
    const auto a2 = activeJson();
    NT_COMPARE(nj::getString(a2, "version"), std::string("1"));
    NT_COMPARE(nj::getString(a2, "failed_version"), std::string("2"));
    NT_COMPARE(nj::getString(a2, "rollback_reason"), std::string("self_check_player_js_unsupported"));
    std::vector<std::string> dirsAfterV2;
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(fs::path(fx.paths.managedRoot) / ext, ec)) {
        if (entry.is_directory()) dirsAfterV2.push_back(entry.path().filename().string());
    }
    NT_COMPARE(dirsAfterV2.size(), std::size_t{1});
    NT_COMPARE(dirsAfterV2.front(), nj::getString(a2, "directory"));

    // 3. Stage 1 deferred keeps LKG v1 without blacklisting v3, then retries cleanly once online.
    NT_VERIFY(writeFile(modePath, "defer"));
    const auto v3 = buildRelease("3", "3");
    const auto r3Defer = fx.installLocal(v3.archivePath);
    NT_VERIFY(!nj::getBool(r3Defer, "ok"));
    NT_VERIFY(nj::getString(r3Defer, "error").contains("deferred"));
    const auto a3Defer = activeJson();
    NT_COMPARE(nj::getString(a3Defer, "version"), std::string("1"));
    NT_COMPARE(nj::getString(a3Defer, "failed_version"), std::string("2"));
    NT_VERIFY(nj::getString(a3Defer, "auto_reason").starts_with("Deferred:"));

    NT_VERIFY(writeFile(modePath, "ok"));
    const auto r3Ok = fx.installLocal(v3.archivePath);
    NT_VERIFY2(nj::getBool(r3Ok, "ok"), r3Ok.dump());
    const auto a3Ok = activeJson();
    NT_COMPARE(nj::getString(a3Ok, "version"), std::string("3"));
    NT_VERIFY(!nj::hasField(a3Ok, "probation"));
    const auto st3 = fx.status(ext);
    NT_VERIFY(st3.has_value());
    NT_COMPARE(st3->version, std::string("3"));

    // 4. Stage 2 manual-upgrade rollback: passes Stage 1, fails hello handshake -> restores v3.
    NT_VERIFY(writeFile(modePath, "ok"));
    const auto v4 = buildRelease("4", "bad-hello");
    const auto r4 = fx.installLocal(v4.archivePath);
    NT_VERIFY(!nj::getBool(r4, "ok"));
    NT_VERIFY(nj::getString(r4, "error").contains("handshake_failed"));
    const auto a4 = activeJson();
    NT_COMPARE(nj::getString(a4, "version"), std::string("3"));
    NT_VERIFY(!nj::hasField(a4, "probation"));
    NT_COMPARE(nj::getString(a4, "failed_version"), std::string("4"));
    NT_COMPARE(nj::getString(a4, "rollback_reason"), std::string("handshake_failed"));
    const auto st4 = fx.status(ext);
    NT_VERIFY(st4.has_value());
    NT_COMPARE(st4->version, std::string("3"));
    NT_COMPARE(st4->approvedVersion, std::string("3"));
}

// Claim: a release that asks for the same optional capability the user declined
// activates without another review. A capability never shown still needs one.
    void declinedOptionalCapabilityIsNotNewAgain()
{
    HostFixture fx;
    fx.timing.launchProbationMs = 100;
    const std::string ext = "example.solver";
    const auto manifestFor = [&](const std::string &version, const std::string &executable, const nj::Json &optional) {
        return nj::Json{
            {"manifest_version", 1}, {"id", ext}, {"name", "Solver Fixture"}, {"version", version},
            {"executable", executable}, {"args", nj::Json::array({version})},
            {"protocol_versions", nj::Json::array({1})}, {"capabilities", nj::Json::array()},
            {"optional_capabilities", optional},
        };
    };
    const fs::path local = fs::path(fx.paths.manifestDirs.front()) / (ext + ".extension.json");
    const fs::path helper = fx.temp.filePath("bin/helper");
    NT_VERIFY(writeFile(helper, shellHelperScript(), true));
    NT_VERIFY(writeFile(local, manifestFor("1", helper.string(), nj::Json::array({"lease"})).dump()));
    NT_VERIFY(fx.start());
    NT_VERIFY2(fx.host->setEnabled(ext, true, false, {}), fx.host->lastError());
    NT_COMPARE(fx.status(ext)->granted.size(), std::size_t{0});
    NT_VERIFY(fx.close());
    std::error_code ec;
    NT_VERIFY(fs::remove(local, ec) && !ec);

    const auto release = [&](const std::string &version, const nj::Json &optional) {
        return writeUnsignedRelease(fx.temp.filePath("archives"), ext, version, {
            {ext + ".extension.json", manifestFor(version, "helper", optional).dump()},
            {"helper", shellHelperScript()},
        }).archivePath;
    };
    NT_VERIFY(fx.start());
    const auto adopted = fx.installLocal(release("2", nj::Json::array({"lease"})), nj::Json{{"adopt_local", true}});
    NT_VERIFY2(nj::getBool(adopted, "ok") && !nj::getBool(adopted, "review_required"), adopted.dump());
    const auto st = fx.status(ext);
    NT_VERIFY(st.has_value());
    NT_COMPARE(st->approvedVersion, std::string("2"));
    NT_COMPARE(st->granted.size(), std::size_t{0});
}

    void unseenCapabilityStillNeedsReview()
{
    HostFixture fx;
    fx.timing.launchProbationMs = 100;
    const std::string ext = "example.solver";
    const fs::path local = fs::path(fx.paths.manifestDirs.front()) / (ext + ".extension.json");
    const fs::path helper = fx.temp.filePath("bin/helper");
    NT_VERIFY(writeFile(helper, shellHelperScript(), true));
    nj::Json manifest{
        {"manifest_version", 1}, {"id", ext}, {"name", "Solver Fixture"}, {"version", "1"},
        {"executable", helper.string()}, {"args", nj::Json::array({"1"})},
        {"protocol_versions", nj::Json::array({1})}, {"capabilities", nj::Json::array()},
        {"optional_capabilities", nj::Json::array({"lease"})},
    };
    NT_VERIFY(writeFile(local, manifest.dump()));
    NT_VERIFY(fx.start());
    NT_VERIFY2(fx.host->setEnabled(ext, true, false, {}), fx.host->lastError());
    NT_VERIFY(fx.close());
    std::error_code ec;
    NT_VERIFY(fs::remove(local, ec) && !ec);

    manifest["version"] = "2";
    manifest["executable"] = "helper";
    manifest["optional_capabilities"] = nj::Json::array({"lease", "work.status"});
    NT_VERIFY(fx.start());
    const auto adopted = fx.installLocal(writeUnsignedRelease(fx.temp.filePath("archives"), ext, "2", {
        {ext + ".extension.json", manifest.dump()},
        {"helper", shellHelperScript()},
    }).archivePath, nj::Json{{"adopt_local", true}});
    NT_VERIFY2(nj::getBool(adopted, "review_required"), adopted.dump());
    NT_COMPARE(nj::getArrayOrEmpty(adopted, "added_capabilities").dump(), std::string("[\"work.status\"]"));
}

// Claim: a release installs and starts when the data folder is reached through a
// symbolic link, such as /home on an image-based system.
    void installsBelowSymlinkedDataFolder()
{
    HostFixture fx;
    std::error_code ec;
    const fs::path real = fx.temp.filePath("real-data");
    const fs::path link = fx.temp.filePath("linked-data");
    NT_VERIFY(fs::create_directories(real, ec) && !ec);
    fs::create_directory_symlink(real, link, ec);
    NT_VERIFY(!ec);
    fx.paths.managedRoot = (link / "managed").string();
    NT_VERIFY(fx.start());
    const std::string ext = "example.solver";
    const nj::Json manifest{
        {"manifest_version", 1}, {"id", ext}, {"name", "Solver Fixture"}, {"version", "1"},
        {"executable", "helper"}, {"args", nj::Json::array({"1"})},
        {"protocol_versions", nj::Json::array({1})}, {"capabilities", nj::Json::array()},
    };
    const auto installed = fx.installLocal(writeUnsignedRelease(fx.temp.filePath("archives"), ext, "1", {
        {ext + ".extension.json", manifest.dump()},
        {"helper", shellHelperScript()},
    }).archivePath);
    NT_VERIFY2(nj::getBool(installed, "ok"), installed.dump());
    NT_VERIFY2(fx.host->setEnabled(ext, true), fx.host->lastError());

    // The release is still trusted after a restart, and a link inside the folder is not.
    NT_VERIFY(fx.close());
    NT_VERIFY(fx.start());
    NT_COMPARE(fx.status(ext)->approvedVersion, std::string("1"));
    NT_VERIFY(fx.status(ext)->state != ExtensionStatus::State::NeedsApproval);
    NT_VERIFY(fx.close());
    const fs::path stored = real / "managed" / ext;
    fs::rename(stored, real / "moved", ec);
    NT_VERIFY(!ec);
    fs::create_directory_symlink(real / "moved", stored, ec);
    NT_VERIFY(!ec);
    NT_VERIFY(ExtensionReleaseStore(fx.paths.managedRoot).records().empty());
}

// Claim: quitting before a new release has passed its launch check restores the
// previous release without recording a failure. Rejects blaming the release.
    void quittingDuringLaunchCheckLeavesReleaseUsable()
{
    HostFixture fx;
    fx.timing.launchProbationMs = 60000;
    NT_VERIFY(fx.start());
    const std::string ext = "example.solver";
    const fs::path slow = fx.temp.filePath("slow-start");
    std::string helper = shellHelperScript();
    helper.insert(helper.find('\n') + 1, "if [ \"$1\" = 2 ] && [ -e '" + slow.string() + "' ]; then sleep 30; fi\n");
    const auto buildRelease = [&](const std::string &version) {
        const nj::Json manifest{
            {"manifest_version", 1}, {"id", ext}, {"name", "Solver Fixture"}, {"version", version},
            {"executable", "helper"}, {"args", nj::Json::array({version})},
            {"protocol_versions", nj::Json::array({1})}, {"capabilities", nj::Json::array()},
        };
        return writeUnsignedRelease(fx.temp.filePath("archives"), ext, version, {
            {ext + ".extension.json", manifest.dump()},
            {"helper", helper},
        });
    };
    const auto active = [&] {
        const auto text = nt::readFile(fs::path(fx.paths.managedRoot) / ext / "active.json");
        return nj::parseJsonObject(text.value_or("{}")).value_or(nj::Json::object());
    };
    const auto v1 = fx.installLocal(buildRelease("1").archivePath);
    NT_VERIFY2(nj::getBool(v1, "ok"), v1.dump());
    NT_VERIFY2(fx.host->setEnabled(ext, true), fx.host->lastError());

    NT_VERIFY(writeFile(slow, ""));
    const auto archive = buildRelease("2").archivePath;
    fx.host->releaseCommand("install", nj::Json{{"archive", archive.string()}, {"confirm_unsigned", true}}, [](nj::Json) {});
    NT_VERIFY(nt::waitFor([&] {
        const auto st = fx.status(ext);
        return active().contains("probation") && st && st->state == ExtensionStatus::State::Starting;
    }, 5000));
    NT_COMPARE(nj::getString(active(), "version"), std::string("2"));
    NT_VERIFY(fx.close());

    fx.timing.launchProbationMs = 5000;
    std::error_code ec;
    NT_VERIFY(fs::remove(slow, ec) && !ec);
    NT_VERIFY(fx.start());
    NT_VERIFY(nt::waitFor([&] {
        return nj::getString(active(), "version") == "1" && !active().contains("restore_approval");
    }, 5000));
    NT_COMPARE(nj::getString(active(), "failed_version"), std::string());
    NT_COMPARE(nj::getString(active(), "rollback_reason"), std::string());

    const auto again = fx.installLocal(archive);
    NT_VERIFY2(nj::getBool(again, "ok"), again.dump());
    NT_COMPARE(nj::getString(active(), "version"), std::string("2"));
}

};

NT_MAIN(ExtensionActivationCheckTest)
