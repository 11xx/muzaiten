#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "extensions/ExtensionManifest.h"
#include "extensions/ExtensionProcess.h"
#include "native/FileAccessLimit.h"
#include "native/Json.h"
#include "native/Process.h"

#include <filesystem>
#include <string>

namespace fs = std::filesystem;
using muzaiten::native::FileAccessLimit;

class FileAccessLimitTest {
public:
    NT_SUITE(FileAccessLimitTest)
        NT_CASE(childOpensOnlyWhatWasAllowed)
        NT_CASE(limitReachesProgramsStartedByTheChild)
        NT_CASE(childCannotSignalOthers)
        NT_CASE(extensionReachesItsOwnFilesOnly)
        NT_CASE(extensionWithoutThePromiseIsUnchanged)
        NT_CASE(manifestAcceptsOneValue)
    NT_END_SUITE()

    void init()
    {
        if (!FileAccessLimit::available()) NT_SKIP("this kernel has no Landlock");
        for (const auto *name : {"private", "own", "extension"}) NT_VERIFY(m_temp.mkpath(name));
        NT_VERIFY(m_temp.writeFile("private/secret", "secret"));
    }

    void childOpensOnlyWhatWasAllowed()
    {
        const auto result = shell("echo mine > \"$OWN/file\" && cat \"$OWN/file\"; "
                                  "cat \"$PRIVATE/secret\" || echo no-read; ls \"$PRIVATE\" || echo no-list; "
                                  "echo x > \"$PRIVATE/new\" || echo no-write; rm \"$PRIVATE/secret\" || echo no-delete");
        NT_COMPARE(result.stdoutData, std::string("mine\nno-read\nno-list\nno-write\nno-delete\n"));
        NT_COMPARE(m_temp.readFile("private/secret").value_or(""), std::string("secret"));
    }

    void limitReachesProgramsStartedByTheChild()
    {
        const auto result = shell("sh -c 'sh -c \"cat $PRIVATE/secret\" || echo no-read'");
        NT_COMPARE(result.stdoutData, std::string("no-read\n"));
    }

    void childCannotSignalOthers()
    {
        muzaiten::native::ProcessSpec other;
        other.executable = "/bin/sleep";
        other.args = {"30"};
        muzaiten::native::EventLoop loop;
        auto sleeping = muzaiten::native::AsyncProcess::start(loop, other, {});
        NT_VERIFY(sleeping.has_value());
        const auto result = shell("kill -0 " + std::to_string((*sleeping)->pid()) + " && echo reached || echo refused");
        (*sleeping)->terminate(std::chrono::milliseconds(0));
        if (result.stdoutData == "reached\n") NT_SKIP("this kernel cannot limit signals");
        NT_COMPARE(result.stdoutData, std::string("refused\n"));
    }

    void extensionReachesItsOwnFilesOnly() { NT_COMPARE(runExtension(R"("file_access": "own",)"), std::string("tmp-ok refused\n")); }

    void extensionWithoutThePromiseIsUnchanged() { NT_COMPARE(runExtension(""), std::string("tmp-ok secret\n")); }

    void manifestAcceptsOneValue()
    {
        const auto manifest = writeManifest(R"("file_access": "music",)");
        NT_VERIFY(!manifest.valid);
    }

private:
    muzaiten::native::ProcessResult shell(const std::string &script) const
    {
        FileAccessLimit::Paths paths;
        paths.readOnly = FileAccessLimit::systemPaths();
        paths.readWrite = {m_temp.filePath("own"), "/dev/null"};
        auto limit = FileAccessLimit::create(paths);
        NT_VERIFY2(limit.has_value(), limit ? "" : limit.error().c_str());
        muzaiten::native::ProcessSpec spec;
        spec.executable = "/bin/sh";
        spec.args = {"-c", script};
        spec.env = {{"OWN", m_temp.filePathString("own")}, {"PRIVATE", m_temp.filePathString("private")}};
        spec.fileAccess = *limit;
        const auto result = muzaiten::native::runSync(spec, std::chrono::milliseconds(5000));
        NT_VERIFY2(result.error.empty(), result.error.c_str());
        return result;
    }

    ExtensionManifest writeManifest(const std::string &extra) const
    {
        const auto secret = m_temp.filePathString("private/secret");
        NT_VERIFY(m_temp.writeFile("extension/helper", "#!/bin/sh\n"
            "t=$(mktemp) && rm \"$t\" && printf 'tmp-ok ' > \"$MUZAITEN_EXTENSION_DATA_DIR/part\"\n"
            "{ cat '" + secret + "' 2>/dev/null || printf refused; echo; } >> \"$MUZAITEN_EXTENSION_DATA_DIR/part\"\n"
            "mv \"$MUZAITEN_EXTENSION_DATA_DIR/part\" \"$MUZAITEN_EXTENSION_DATA_DIR/result\"\nsleep 5\n"));
        fs::permissions(m_temp.filePath("extension/helper"), fs::perms::owner_all);
        NT_VERIFY(m_temp.writeFile("extension/example.extension.json",
            R"({"manifest_version": 1, "id": "example.files", "name": "Example", "version": "1.0", )" + extra
            + R"("executable": "./helper", "protocol_versions": [1], "capabilities": ["actions"]})"));
        return ExtensionManifestReader::read(m_temp.filePathString("extension/example.extension.json"));
    }

    std::string runExtension(const std::string &extra) const
    {
        const auto manifest = writeManifest(extra);
        NT_VERIFY2(manifest.valid, manifest.status.message.c_str());
        std::error_code ec;
        fs::remove_all(m_temp.filePath("run"), ec);
        ExtensionProcess process(manifest, m_temp.filePathString("run/data"), m_temp.filePathString("run/state"),
                                 m_temp.filePathString("run/cache"));
        NT_VERIFY(process.start());
        const bool finished = nt::waitFor([&] { return fs::exists(m_temp.filePath("run/data/result")); }, 4000);
        const auto text = m_temp.readFile("run/data/result").value_or("");
        process.stop();
        (void)nt::waitFor([&] { return !process.running(); }, 5000);
        NT_VERIFY(finished);
        return text;
    }

    nt::TempDir m_temp{"file-access-"};
};

NT_MAIN(FileAccessLimitTest)
