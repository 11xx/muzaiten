#include "extensions/ExtensionAuth.h"
#include "extensions/ExtensionHost.h"
#include "native/Json.h"
#include "native/Log.h"
#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;
namespace nj = muzaiten::native;

bool protectedValue(std::string_view text)
{
    return text.contains("synthetic-masked-sentinel") || text.contains("synthetic-code-sentinel")
        || text.contains("synthetic-url-sentinel") || text.contains("/synthetic-callback?");
}

std::atomic_bool leaked = false;
nj::LogSink previousSink;

void captureLogMessages(nj::LogLevel level, std::string_view category, std::string_view message)
{
    if (protectedValue(message)) {
        leaked = true;
    } else if (previousSink) {
        previousSink(level, category, message);
    }
}

std::vector<std::string> splitNonEmptyLines(const std::string &text)
{
    std::vector<std::string> lines;
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t nl = text.find('\n', pos);
        const std::size_t end = (nl == std::string::npos) ? text.size() : nl;
        std::string line = text.substr(pos, end - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) lines.push_back(std::move(line));
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return lines;
}

bool containsLine(const std::vector<std::string> &lines, std::string_view needle)
{
    return std::ranges::find(lines, needle) != lines.end();
}

int countLine(const std::vector<std::string> &lines, std::string_view needle)
{
    return static_cast<int>(std::ranges::count(lines, needle));
}

bool openSignInUrl(const std::string &url)
{
    if (url.empty()) return false;
    const auto program = nt::findExecutable("xdg-open");
    if (!program) return false;
    nt::ProcessSpec spec;
    spec.executable = program->string();
    spec.args = {url};
    const auto result = nt::runProcess(spec, 5000);
    return result.error.empty();
}

// Headless equivalent of a frontend sign-in driver over CoreClient/ExtensionHost.
class SignInDriver final {
public:
    explicit SignInDriver(CoreClient &client, ExtensionHost *host) : m_client(client)
    {
        m_extConn = m_client.extensionsChanged.connectScoped(m_alive.token(), [this] {
            if (!m_owner.empty()) refresh();
        });
        if (host) {
            m_signInConn = host->signInChanged.connectScoped(m_alive.token(), [this](const std::string &id) {
                if (!m_owner.empty() && id == m_extension) refresh();
            });
        }
    }

    bool active() const { return !m_owner.empty(); }
    const ExtensionSignIn::View &view() const { return m_view; }
    bool hasPrompt() const
    {
        return !m_owner.empty() && m_view.state == ExtensionSignIn::State::Pending && m_view.prompt.has_value();
    }
    bool waitingForCallback() const { return hasPrompt() && m_view.prompt->waiting; }

    bool begin(const std::string &id, const ExtensionConnectionRef &ref)
    {
        m_extension = id;
        m_owner = nt::randomUuid();
        m_view = {};
        std::optional<bool> started;
        m_client.queryValue(m_alive.token(), [id, ref, owner = m_owner](AppCore &core) {
            return core.extensionHost() && core.extensionHost()->beginSignIn(id, ref, owner);
        }, [this, owner = m_owner, &started](Async::Result<bool> result) {
            started = result.ok() && *result.value;
            if (owner != m_owner) return;
            if (!*started) {
                m_owner.clear();
                m_view.state = ExtensionSignIn::State::Unavailable;
                return;
            }
            refresh();
        });
        return nt::waitFor([&started] { return started.has_value(); }, 5000) && *started;
    }

    void cancel()
    {
        if (m_owner.empty()) return;
        const std::string id = m_extension;
        const std::string owner = m_owner;
        m_owner.clear();
        m_view = {};
        m_view.state = ExtensionSignIn::State::Cancelled;
        m_client.post([id, owner](AppCore &core) {
            if (auto *host = core.extensionHost()) host->cancelSignIn(id, owner);
        });
    }

    void answer(const std::string &value = {})
    {
        NT_VERIFY(hasPrompt());
        const std::string ticket = m_view.prompt->ticket;
        const std::string id = m_extension;
        const std::string owner = m_owner;
        m_client.post([id, owner, ticket, value](AppCore &core) {
            if (auto *host = core.extensionHost()) host->answerSignIn(id, owner, ticket, value);
        });
    }

    void launch()
    {
        NT_VERIFY(hasPrompt());
        const std::string ticket = m_view.prompt->ticket;
        const std::string id = m_extension;
        const std::string owner = m_owner;
        m_client.queryValue(m_alive.token(), [id, owner, ticket](AppCore &core) {
            auto *host = core.extensionHost();
            return host ? host->prepareSignInLaunch(id, owner, ticket) : std::shared_ptr<ExtensionSignIn::Launch>{};
        }, [this, id, owner, ticket](Async::Result<std::shared_ptr<ExtensionSignIn::Launch>> result) {
            if (owner != m_owner) return;
            const auto permit = result.ok() ? *result.value : std::shared_ptr<ExtensionSignIn::Launch>{};
            if (!permit) {
                refresh();
                return;
            }
            const std::string url = permit->claim();
            const bool opened = openSignInUrl(url);
            m_client.post([id, owner, ticket, opened](AppCore &core) {
                if (auto *host = core.extensionHost()) host->signInLaunched(id, owner, ticket, opened);
            });
        });
    }

    void refresh()
    {
        if (m_owner.empty()) return;
        if (m_querying) {
            m_dirty = true;
            return;
        }
        m_querying = true;
        m_client.queryValue(m_alive.token(), [id = m_extension, owner = m_owner](AppCore &core) {
            return core.extensionHost() ? core.extensionHost()->signInView(id, owner) : ExtensionSignIn::View{};
        }, [this, owner = m_owner](Async::Result<ExtensionSignIn::View> result) {
            m_querying = false;
            const bool dirty = std::exchange(m_dirty, false);
            if (owner == m_owner) {
                m_view = result.ok() ? *result.value : ExtensionSignIn::View{};
                if (m_view.state != ExtensionSignIn::State::Pending) {
                    m_owner.clear();
                }
            }
            if (dirty) refresh();
        });
    }

private:
    CoreClient &m_client;
    std::string m_extension;
    std::string m_owner;
    ExtensionSignIn::View m_view;
    bool m_querying = false;
    bool m_dirty = false;
    nj::AliveGuard m_alive;
    nj::ScopedConnection m_extConn;
    nj::ScopedConnection m_signInConn;
};

class SignInFixture {
public:
    // The test suite runs with a private bus. The runtime selects a separate
    // store for each case, including helpers, approvals and diagnostic files.
    nt::TempDir root{"muzaiten-signin-test-"};
    nt::RuntimeFixture runtime;

    fs::path opener() const { return root.filePath("bin/xdg-open"); }

    std::vector<std::string> launches() const
    {
        const auto text = nt::readFile(root.filePath("browser-checks"));
        return text ? splitNonEmptyLines(*text) : std::vector<std::string>{};
    }

    fs::path statusRoot() const { return root.filePath("state/extensions"); }

    std::vector<std::string> checks(const std::string &id = "fixture.auth") const
    {
        const auto text = nt::readFile(statusRoot() / id / "auth-checks");
        return text ? splitNonEmptyLines(*text) : std::vector<std::string>{};
    }

    bool add(const std::string &id, const std::string &mode)
    {
        const fs::path bin = root.filePath(id + ".py");
        const char *fixtureEnv = std::getenv("MUZAITEN_AUTH_FIXTURE");
        const std::string fixture = fixtureEnv ? fixtureEnv : "";
        if (!nt::fileExists(bin) && !nt::copyFile(fixture, bin)) return false;
        std::error_code ec;
        fs::permissions(bin, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec,
                        fs::perm_options::replace, ec);
        if (ec) return false;
        const fs::path manifests = root.filePath("data/extensions");
        fs::create_directories(manifests, ec);
        if (ec) return false;
        const nj::Json manifest{
            {"manifest_version", 1},
            {"id", id},
            {"name", "Synthetic " + id},
            {"version", "1"},
            {"executable", bin.string()},
            {"args", nj::Json::array({"--id", id, "--case", mode})},
            {"protocol_versions", nj::Json::array({1})},
            {"capabilities", nj::Json::array({"connections", "actions"})},
            {"optional_capabilities", nj::Json::array({"auth.interaction"})},
            {"actions", nj::Json::array({nj::Json{
                {"id", "change"},
                {"label", "Change"},
                {"placement", "extensions-menu"},
                {"input", "none"},
            }})},
        };
        return nt::writeFile(manifests / (id + ".extension.json"), manifest.dump());
    }

    ExtensionHost *host() { return runtime.core().extensionHost(); }

    bool start()
    {
        const fs::path bin = root.filePath("bin");
        std::error_code ec;
        fs::create_directories(bin, ec);
        if (ec) return false;
        static constexpr std::string_view kOpenerScript = R"OPEN(#!/bin/sh
case "$#" in 1) ;; *) exit 9 ;; esac
case "$1" in
  'https://sign-in.example.invalid/start?opaque=synthetic-url-sentinel')
    printf '%s\n' synthetic-destination >> "$MUZAITEN_STATE_ROOT/browser-checks"
    ;;
  *) printf '%s\n' unexpected-destination >> "$MUZAITEN_STATE_ROOT/browser-checks"; exit 9 ;;
esac
printf '%s\n' synthetic-url-sentinel >&2
)OPEN";
        if (!nt::writeFile(opener(), kOpenerScript)) return false;
        fs::permissions(opener(), fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec,
                        fs::perm_options::replace, ec);
        if (ec) return false;
        ::setenv("PATH", bin.c_str(), 1);
        ::setenv("MUZAITEN_STATE_ROOT", root.pathString().c_str(), 1);
        return runtime.start() && nt::waitFor([this] {
            return nj::getBool(host()->handleIpc("extensions-status", nj::Json::object()), "storage_ready");
        }, 5000);
    }

    bool approveConnect(const std::string &id, bool grant)
    {
        return host()->setEnabled(id, true, false,
                grant ? std::vector<std::string>{"auth.interaction"} : std::vector<std::string>{})
            && nj::getBool(host()->handleIpc("extensions-connect", nj::Json{{"id", id}}), "ok");
    }

    ExtensionStatus status(const std::string &id = "fixture.auth")
    {
        const auto statuses = host()->extensions();
        for (const auto &entry : statuses) {
            if (entry.id == id) return entry;
        }
        return {};
    }

    bool cleanDiagnostics()
    {
        const auto statusJson = host()->handleIpc("extensions-status", nj::Json::object());
        if (protectedValue(statusJson.dump())) return false;
        for (const auto &extension : host()->extensions()) {
            const auto logText = nt::readFile(root.filePath("cache/extensions/" + extension.id + "/host.log"));
            if (logText && protectedValue(*logText)) return false;
        }
        return !leaked;
    }
};

std::optional<nt::ScopedEnv> g_savedPath;
std::optional<nt::ScopedEnv> g_savedRoot;

} // namespace

class ExtensionSignInTest final {
public:
    NT_SUITE(ExtensionSignInTest)
    NT_CASE(optionalGrantAndUserInitiation)
    NT_DATA_CASE(typedForms)
    NT_CASE(separateHelpers)
    NT_DATA_CASE(terminalPaths)
    NT_END_SUITE()

    void init()
    {
        g_savedPath.emplace(nt::ScopedEnv::preserve("PATH"));
        g_savedRoot.emplace(nt::ScopedEnv::preserve("MUZAITEN_STATE_ROOT"));
        leaked = false;
        previousSink = nj::setLogSink(captureLogMessages);
    }

    void cleanup()
    {
        g_savedPath.reset();
        g_savedRoot.reset();
        nj::setLogSink(std::move(previousSink));
        previousSink = {};
        NT_VERIFY(!leaked);
    }

    void optionalGrantAndUserInitiation()
{
    SignInFixture fixture;
    const std::string id = "fixture.auth";
    NT_VERIFY(fixture.add(id, "confirm"));
    NT_VERIFY(fixture.start());
    std::vector<std::string> notices;
    auto noticeConn = fixture.runtime.host().notice.connectScoped([&](const std::string &msg, int) {
        notices.push_back(msg);
    });
    Track queued;
    queued.path = fixture.root.filePath("synthetic-track.flac").string();
    queued.title = "Queued before sign-in";
    fixture.runtime.client().player()->appendTracks({queued});
    NT_TRY_VERIFY(fixture.runtime.client().player()->queue().size() == 1);
    NT_VERIFY(fixture.approveConnect(id, false));
    NT_TRY_VERIFY(containsLine(fixture.checks(), "capability_denied"));
    NT_VERIFY(!fixture.status(id).signInAvailable);
    NT_VERIFY(!nj::getBool(fixture.host()->handleIpc("extensions-sign-in", nj::Json{{"id", id}}), "ok"));
    NT_VERIFY(!containsLine(fixture.checks(), "begun"));
    NT_VERIFY(fixture.approveConnect(id, true));
    NT_TRY_VERIFY(containsLine(fixture.checks(), "interaction_unavailable"));
    NT_TRY_VERIFY(fixture.status(id).signInAvailable && !fixture.status(id).connections.empty());

    SignInDriver driver(fixture.runtime.client(), fixture.host());
    NT_VERIFY(!driver.hasPrompt());
    NT_VERIFY(driver.begin(id, fixture.status(id).connections.front().ref));
    NT_TRY_VERIFY(driver.hasPrompt());
    NT_VERIFY(containsLine(fixture.checks(), "begun"));
    NT_VERIFY(containsLine(fixture.checks(), "foreign-flow"));
    NT_VERIFY(containsLine(fixture.checks(), "foreign-generation"));
    NT_VERIFY(containsLine(fixture.checks(), "unsafe-url"));
    NT_VERIFY(std::holds_alternative<ExtensionSignIn::Confirm>(driver.view().prompt->form));
    driver.answer();
    NT_TRY_COMPARE(countLine(fixture.checks(), "confirmed"), 1);
    NT_TRY_VERIFY(!driver.active() && fixture.status(id).signInAvailable);
    NT_VERIFY(fixture.status().readiness.front().state == ExtensionReadiness::State::NeedsSignIn);
    const auto queueAfter = fixture.runtime.client().player()->queue();
    NT_COMPARE(queueAfter.size(), std::size_t{1});
    NT_COMPARE(queueAfter.front().path, queued.path);
    NT_VERIFY(!containsLine(fixture.checks(), "unexpected-answer"));
    NT_VERIFY(fixture.launches().empty());
    for (const auto &notice : notices) NT_VERIFY(!protectedValue(notice));
    NT_VERIFY(fixture.cleanDiagnostics());
}

void typedForms_data()
{
    nt::addRow("choose", std::string("choose"), std::string("chosen"));
    nt::addRow("open-url", std::string("open-url"), std::string("opened"));
    nt::addRow("device-code", std::string("device-code"), std::string("opened"));
    nt::addRow("masked-input", std::string("masked-input"), std::string("submitted"));
    nt::addRow("loopback", std::string("loopback"), std::string("callback"));
    nt::addRow("loopback-denial", std::string("denied"), std::string("denied"));
    nt::addRow("continued-prompt", std::string("continued"), std::string("submitted"));
}

    void typedForms()
{
    auto [mode, outcome] = nt::fetch<std::string, std::string>();
    SignInFixture fixture;
    const std::string id = "fixture.auth";
    NT_VERIFY(fixture.add(id, mode));
    NT_VERIFY(fixture.start());
    NT_VERIFY(fixture.approveConnect(id, true));
    NT_TRY_VERIFY(fixture.status(id).signInAvailable && !fixture.status(id).connections.empty());

    SignInDriver driver(fixture.runtime.client(), fixture.host());
    NT_VERIFY(driver.begin(id, fixture.status(id).connections.front().ref));
    NT_TRY_VERIFY(driver.hasPrompt());

    std::string answerValue;
    bool isLaunch = false;
    if (mode == "choose") {
        const auto *choices = std::get_if<ExtensionSignIn::Choose>(&driver.view().prompt->form);
        NT_VERIFY(choices != nullptr && choices->options.size() >= 2);
        NT_COMPARE(choices->options.at(0).label, std::string("<b>One</b>"));
        answerValue = choices->options.at(1).id;
    }
    if (mode == "loopback" || mode == "denied") {
        NT_TRY_VERIFY(driver.hasPrompt() && std::holds_alternative<ExtensionSignIn::OpenUrl>(driver.view().prompt->form));
        NT_VERIFY(containsLine(fixture.checks(), "pre-consent-callback-rejected"));
        NT_TRY_VERIFY(containsLine(fixture.checks(), "foreign-ticket"));
        isLaunch = true;
    }
    if (mode == "open-url" || mode == "device-code") {
        isLaunch = true;
    }
    if (mode == "continued") {
        NT_VERIFY(std::holds_alternative<ExtensionSignIn::Confirm>(driver.view().prompt->form));
        driver.answer();
        NT_TRY_VERIFY(driver.hasPrompt() && std::holds_alternative<ExtensionSignIn::MaskedInput>(driver.view().prompt->form));
    }
    if (mode == "masked-input" || mode == "continued") {
        NT_VERIFY(std::holds_alternative<ExtensionSignIn::MaskedInput>(driver.view().prompt->form));
        if (mode == "masked-input") {
            NT_VERIFY(!ExtensionSignIn::validMaskedValue(std::string(1025, 'x')));
            std::string overLimitUtf8;
            overLimitUtf8.reserve(513 * 2);
            for (int i = 0; i < 513; ++i) overLimitUtf8 += "\xC3\xA9";
            NT_VERIFY(!ExtensionSignIn::validMaskedValue(overLimitUtf8));
            std::string value = "synthetic-masked-sentinel\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x92\xBB";
            value.append(1024 - value.size(), 'x');
            NT_VERIFY(ExtensionSignIn::validMaskedValue(value));
            answerValue = value;
        } else {
            answerValue = "synthetic-masked-sentinel";
            NT_VERIFY(ExtensionSignIn::validMaskedValue(answerValue));
        }
    }
    if (mode == "device-code") {
        const auto *device = std::get_if<ExtensionSignIn::DeviceCode>(&driver.view().prompt->form);
        NT_VERIFY(device != nullptr);
        NT_COMPARE(device->code, std::string("synthetic-code-sentinel"));
    }
    NT_VERIFY(fixture.cleanDiagnostics());
    NT_VERIFY(fixture.launches().empty());
    if (isLaunch) driver.launch();
    else driver.answer(answerValue);

    NT_TRY_COMPARE(countLine(fixture.checks(), outcome), 1);
    NT_TRY_VERIFY(!driver.active() && fixture.status(id).signInAvailable);
    if (mode == "loopback" || mode == "denied") {
        NT_TRY_VERIFY(containsLine(fixture.checks(), "replay-closed"));
        NT_COMPARE(countLine(fixture.checks(), "wrong-callback-rejected"), 3);
        NT_VERIFY(containsLine(fixture.checks(), "callback-http-ok"));
    }
    if (mode == "device-code" || mode == "open-url" || mode == "loopback" || mode == "denied") {
        NT_TRY_COMPARE(fixture.launches(), (std::vector<std::string>{"synthetic-destination"}));
    } else {
        NT_VERIFY(fixture.launches().empty());
    }
    NT_VERIFY(!containsLine(fixture.checks(), "unexpected-answer"));
    NT_VERIFY(fixture.cleanDiagnostics());
}

    void separateHelpers()
{
    SignInFixture fixture;
    const std::string first = "fixture.auth";
    const std::string second = "fixture.other";
    NT_VERIFY(fixture.add(first, "confirm") && fixture.add(second, "confirm"));
    NT_VERIFY(fixture.start());
    NT_VERIFY(fixture.approveConnect(first, true) && fixture.approveConnect(second, true));
    NT_TRY_VERIFY(fixture.status(first).signInAvailable && fixture.status(second).signInAvailable
        && !fixture.status(first).connections.empty() && !fixture.status(second).connections.empty());

    SignInDriver left(fixture.runtime.client(), fixture.host());
    SignInDriver right(fixture.runtime.client(), fixture.host());
    NT_VERIFY(left.begin(first, fixture.status(first).connections.front().ref));
    NT_VERIFY(right.begin(second, fixture.status(second).connections.front().ref));
    NT_TRY_VERIFY(left.hasPrompt() && right.hasPrompt());
    left.cancel();
    right.answer();
    NT_TRY_COMPARE(countLine(fixture.checks(first), "cancelled"), 1);
    NT_TRY_COMPARE(countLine(fixture.checks(second), "confirmed"), 1);
    NT_VERIFY(!containsLine(fixture.checks(first), "confirmed"));
    NT_VERIFY(!containsLine(fixture.checks(second), "cancelled"));
}

void terminalPaths_data()
{
    nt::addRow("cancel", std::string("cancel"));
    nt::addRow("expired-callback", std::string("timeout"));
    nt::addRow("reopen", std::string("reopen"));
    nt::addRow("replace", std::string("replace"));
    nt::addRow("remove", std::string("remove"));
    nt::addRow("disable", std::string("disable"));
    nt::addRow("reapproval", std::string("reapproval"));
    nt::addRow("exit", std::string("exit"));
    nt::addRow("shutdown", std::string("shutdown"));
    nt::addRow("forged-reply", std::string("forged-reply"));
    nt::addRow("no-desktop-opener", std::string("open-url"));
    nt::addRow("helper-failure", std::string("failed"));
}

    void terminalPaths()
{
    const auto mode = nt::fetch<std::string>();
    SignInFixture fixture;
    const std::string id = "fixture.auth";
    NT_VERIFY(fixture.add(id, mode));
    NT_VERIFY(fixture.start());
    NT_VERIFY(fixture.approveConnect(id, true));
    NT_TRY_VERIFY(fixture.status(id).signInAvailable && !fixture.status(id).connections.empty());
    const auto original = fixture.status().connections.front().ref;
    if (mode == "open-url") {
        // The background request must reach the host before a user flow exists.
        NT_TRY_COMPARE(countLine(fixture.checks(), "interaction_unavailable"), 1);
        std::error_code ec;
        NT_VERIFY(fs::remove(fixture.opener(), ec) && !ec);
    }

    SignInDriver driver(fixture.runtime.client(), fixture.host());
    NT_VERIFY(driver.begin(id, original));
    if (mode == "failed" || mode == "forged-reply") {
        NT_TRY_VERIFY(containsLine(fixture.checks(), "begun") && !driver.active());
        NT_VERIFY(!driver.hasPrompt());
    } else {
        NT_TRY_VERIFY(driver.hasPrompt());
        if (mode == "cancel") driver.cancel();
        if (mode == "open-url") driver.launch();
        if (mode == "timeout") {
            NT_TRY_VERIFY(driver.hasPrompt() && std::holds_alternative<ExtensionSignIn::OpenUrl>(driver.view().prompt->form));
            driver.launch();
            NT_TRY_VERIFY(containsLine(fixture.checks(), "callback-in-flight"));
        }
        if (mode == "reopen" || mode == "replace" || mode == "remove") {
            driver.answer();
            NT_TRY_VERIFY(driver.waitingForCallback());
        }
        if (mode == "reopen" || mode == "replace" || mode == "exit") {
            NT_VERIFY(nj::getBool(fixture.host()->handleIpc("extensions-invoke",
                nj::Json{{"id", id}, {"action", "change"}}), "ok"));
        }
        if (mode == "remove") {
            auto args = original.toJson();
            args["id"] = id;
            NT_VERIFY(nj::getBool(fixture.host()->handleIpc("extensions-remove-connection", args), "ok"));
        }
        if (mode == "disable") NT_VERIFY(fixture.host()->setEnabled(id, false));
        if (mode == "reapproval") {
            NT_VERIFY(fixture.add(id, "choose"));
            NT_VERIFY(!fixture.host()->setEnabled(id, true));
            NT_VERIFY(driver.hasPrompt());
            std::optional<bool> approved;
            fixture.host()->approveUpdate(id, {}, [&](bool ok, std::string) { approved = ok; });
            NT_TRY_VERIFY(approved.has_value());
            NT_VERIFY(*approved);
        }
        if (mode == "shutdown") NT_VERIFY(fixture.runtime.shutdown());
        NT_TRY_VERIFY(!driver.active());
    }
    if (mode == "open-url") NT_TRY_COMPARE(countLine(fixture.checks(), "interaction_unavailable"), 2);
    if (mode == "cancel") NT_TRY_COMPARE(countLine(fixture.checks(), "cancelled"), 1);
    if (mode == "timeout" || mode == "reopen" || mode == "replace" || mode == "remove") {
        NT_TRY_VERIFY(containsLine(fixture.checks(), "stale-listener-closed"));
        NT_COMPARE(countLine(fixture.checks(), "callback"), 0);
    }
    if (mode == "timeout") {
        NT_COMPARE(countLine(fixture.checks(), "timed_out"), 1);
        NT_VERIFY(containsLine(fixture.checks(), "partial-callback-closed"));
    }
    if (mode == "reopen" || mode == "replace") {
        NT_TRY_VERIFY(containsLine(fixture.checks(), "old-scope"));
        const auto status = fixture.status();
        const auto current = std::ranges::find_if(status.connections, [](const auto &row) { return row.connected; });
        NT_VERIFY(current != status.connections.end());
        if (mode == "reopen") {
            NT_COMPARE(current->ref.id, original.id);
            NT_COMPARE(current->ref.generation, original.generation + 1);
        } else {
            NT_VERIFY(current->ref.id != original.id);
        }
    }
    if (mode == "timeout") {
        NT_TRY_COMPARE(fixture.launches(), (std::vector<std::string>{"synthetic-destination"}));
    } else {
        NT_VERIFY(fixture.launches().empty());
    }
    NT_VERIFY(!containsLine(fixture.checks(), "unexpected-answer"));
    if (mode != "shutdown") NT_VERIFY(fixture.cleanDiagnostics());
}

};

NT_MAIN(ExtensionSignInTest)
