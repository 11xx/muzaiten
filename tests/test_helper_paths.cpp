#include "artwork/ArtworkSignerClient.h"
#include "core/HelperPaths.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

namespace fs = std::filesystem;
using namespace muzaiten::helper_paths;

int gFailures = 0;

void check(bool cond, std::string_view msg)
{
    if (!cond) {
        std::cerr << "FAIL: " << msg << "\n";
        ++gFailures;
    }
}

void writeExecutable(const fs::path &path, std::string_view body = "#!/bin/sh\nexit 0\n")
{
    fs::create_directories(path.parent_path());
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << body;
    }
    ::chmod(path.c_str(), 0700);
}

void writeRegularFile(const fs::path &path, std::string_view body = "data\n")
{
    fs::create_directories(path.parent_path());
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << body;
    }
    ::chmod(path.c_str(), 0644);
}

struct ScopedEnv {
    std::string name;
    bool hadPrev = false;
    std::string prev;

    explicit ScopedEnv(std::string key)
        : name(std::move(key))
    {
        if (const char *v = std::getenv(name.c_str()); v != nullptr) {
            hadPrev = true;
            prev = v;
        }
    }

    ~ScopedEnv()
    {
        if (hadPrev) {
            ::setenv(name.c_str(), prev.c_str(), 1);
        } else {
            ::unsetenv(name.c_str());
        }
    }

    void set(const std::string &val) { ::setenv(name.c_str(), val.c_str(), 1); }
    void unset() { ::unsetenv(name.c_str()); }
};

void testSiblingAndLibexecResolution(const fs::path &root)
{
    // 1. Sibling <exe_dir>/<helper> wins over ../libexec/muzaiten/<helper>.
    {
        const fs::path prefix = root / "sibling-tree";
        const fs::path selfBin = prefix / "bin" / "muzaiten";
        const fs::path sibling = prefix / "bin" / "muzaiten-umber";
        const fs::path libexecHelper = prefix / "libexec" / "muzaiten" / "muzaiten-umber";
        writeExecutable(selfBin);
        writeExecutable(sibling);
        writeExecutable(libexecHelper);

        ResolveOptions opts;
        opts.selfExecutableOverride = selfBin;
        opts.installLibexecDirOverride = root / "nonexistent-install";
        const std::string resolved = resolveHelperExecutable("muzaiten-umber", opts);
        check(resolved == sibling.string(), "sibling <exe_dir> resolves first: got=" + resolved);
    }

    // 2. Sibling ../libexec/muzaiten/<helper> resolves from bin/muzaiten and preserves symlink basename.
    {
        const fs::path prefix = root / "installed-tree";
        const fs::path selfBin = prefix / "bin" / "muzaiten";
        const fs::path libexecDir = prefix / "libexec" / "muzaiten";
        const fs::path runtimeLink = libexecDir / "muzaiten-runtime";
        const fs::path signerBin = libexecDir / "muzaiten-artwork-signer";
        writeExecutable(selfBin);
        writeExecutable(signerBin);
        fs::create_directories(libexecDir);
        fs::create_symlink("../../bin/muzaiten", runtimeLink);

        ResolveOptions opts;
        opts.selfExecutableOverride = selfBin;
        opts.installLibexecDirOverride = root / "nonexistent-install";

        const std::string resolvedRuntime = resolveHelperExecutable("muzaiten-runtime", opts);
        check(resolvedRuntime == runtimeLink.string(),
              "../libexec/muzaiten/muzaiten-runtime preserves symlink basename: got=" + resolvedRuntime);

        const std::string resolvedSigner = resolveHelperExecutable("muzaiten-artwork-signer", opts);
        check(resolvedSigner == signerBin.string(),
              "../libexec/muzaiten/muzaiten-artwork-signer resolves cleanly: got=" + resolvedSigner);

        // 3. Sibling ../../bin/<helper> resolves from libexec/muzaiten/muzaiten-umber.
        ResolveOptions fromLibexec;
        fromLibexec.selfExecutableOverride = libexecDir / "muzaiten-umber";
        fromLibexec.installLibexecDirOverride = root / "nonexistent-install";
        const std::string resolvedCli = resolveHelperExecutable("muzaiten", fromLibexec);
        check(resolvedCli == selfBin.string(),
              "../../bin/muzaiten resolves from libexec/muzaiten/: got=" + resolvedCli);
    }

    // 4. Configured install libexec directory fallback works when relative paths are absent.
    {
        const fs::path isolatedSelf = root / "isolated-bin" / "muzaiten";
        const fs::path installDir = root / "configured-libexec";
        const fs::path installedSigner = installDir / "muzaiten-artwork-signer";
        writeExecutable(isolatedSelf);
        writeExecutable(installedSigner);

        ResolveOptions opts;
        opts.selfExecutableOverride = isolatedSelf;
        opts.installLibexecDirOverride = installDir;
        const std::string resolved = resolveHelperExecutable("muzaiten-artwork-signer", opts);
        check(resolved == installedSigner.string(),
              "configured install libexec fallback resolves: got=" + resolved);
    }

    // 5. Directories with the helper's name are never accepted as executables.
    {
        const fs::path dirTree = root / "dir-trap";
        const fs::path selfBin = dirTree / "bin" / "muzaiten";
        writeExecutable(selfBin);
        fs::create_directories(dirTree / "bin" / "muzaiten-artwork-signer");

        ResolveOptions opts;
        opts.selfExecutableOverride = selfBin;
        opts.installLibexecDirOverride = root / "nonexistent-install";
        const std::string resolved = resolveHelperExecutable("muzaiten-artwork-signer", opts);
        check(resolved.empty(), "directory named like helper is rejected: got=" + resolved);
    }
}

void testSignerRejectsPathPoisoning(const fs::path &root)
{
    ScopedEnv pathGuard("PATH");
    ScopedEnv signerEnvGuard("MUZAITEN_ARTWORK_SIGNER_BIN");
    signerEnvGuard.unset();

    const fs::path poisonDir = root / "poison-path";
    const fs::path trapMarker = root / "poison-executed";
    const fs::path fakeSigner = poisonDir / "muzaiten-artwork-signer";
    writeExecutable(fakeSigner,
                    "#!/bin/sh\necho poisoned > \"" + trapMarker.string() + "\"\nexit 0\n");
    pathGuard.set(poisonDir.string() + ":/usr/bin:/bin");

    // HelperPaths with allowPathFallback=false (default) MUST ignore PATH.
    {
        const fs::path isolatedSelf = root / "no-signer-prefix" / "bin" / "muzaiten";
        writeExecutable(isolatedSelf);

        ResolveOptions opts;
        opts.envVar = "MUZAITEN_ARTWORK_SIGNER_BIN";
        opts.selfExecutableOverride = isolatedSelf;
        opts.installLibexecDirOverride = root / "nonexistent-install";
        opts.allowPathFallback = false;

        const std::string resolved = resolveHelperExecutable("muzaiten-artwork-signer", opts);
        check(resolved.empty(), "missing muzaiten-artwork-signer ignores fake binary in PATH: got=" + resolved);

        // Bare non-path env override MUST also be rejected (never delegated to PATH).
        signerEnvGuard.set("muzaiten-artwork-signer");
        const std::string resolvedBareEnv = resolveHelperExecutable("muzaiten-artwork-signer", opts);
        check(resolvedBareEnv.empty(), "bare env name is never searched on PATH: got=" + resolvedBareEnv);
        signerEnvGuard.unset();
    }

    // ArtworkSignerClient itself MUST refuse bare/missing binary without executing PATH fake.
    {
        muzaiten::artwork::ArtworkSignerClient::Options clientOpts;
        clientOpts.binaryOverride = "muzaiten-artwork-signer"; // bare name: must refuse, never execvp!
        muzaiten::artwork::ArtworkSignerClient client(std::move(clientOpts));

        const std::vector<std::uint8_t> sample{0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
        const auto res = client.sign(sample);
        check(!res.ok && res.error == "signer-binary-missing",
              "ArtworkSignerClient refuses bare binary name without PATH fallback: error=" + res.error);
        check(!fs::exists(trapMarker), "fake PATH signer was NEVER executed");
    }

    // Also verify explicit missing absolute path returns signer-binary-missing and never falls back to PATH.
    {
        muzaiten::artwork::ArtworkSignerClient::Options clientOpts;
        clientOpts.binaryOverride = (root / "missing-dir" / "muzaiten-artwork-signer").string();
        muzaiten::artwork::ArtworkSignerClient client(std::move(clientOpts));

        const std::vector<std::uint8_t> sample{0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
        const auto res = client.sign(sample);
        check(!res.ok && res.error == "signer-binary-missing",
              "ArtworkSignerClient refuses missing absolute path cleanly: error=" + res.error);
        check(!fs::exists(trapMarker), "fake PATH signer still NEVER executed");
    }
}

void testHelperModuleResolution(const fs::path &root)
{
    ScopedEnv pathGuard("PATH");
    ScopedEnv modEnvGuard("MUZAITEN_AUDIO_VERIFY_MODULE");
    modEnvGuard.unset();

    constexpr std::string_view kModule = "libmuzaiten-audio-verify.so";

    // 1. Non-executable readable regular file is accepted by resolveHelperModule
    //    and rejected by resolveHelperExecutable.
    {
        const fs::path dir = root / "mod-readable";
        const fs::path selfBin = dir / "muzaiten";
        const fs::path modFile = dir / kModule;
        writeExecutable(selfBin);
        writeRegularFile(modFile, "not-exec-module");

        check(isReadableRegularFile(modFile), "0644 module is a readable regular file");
        check(!isExecutableRegularFile(modFile), "0644 module is not executable");

        ResolveOptions opts;
        opts.selfExecutableOverride = selfBin;
        opts.installLibexecDirOverride = root / "nonexistent-install";
        check(resolveHelperModule(kModule, opts) == modFile.string(),
              "resolveHelperModule accepts non-executable 0644 sibling module");
        check(resolveHelperExecutable(kModule, opts).empty(),
              "resolveHelperExecutable rejects non-executable 0644 file");
    }

    // 2. Build-tree test executables 1 and 2 directories below build/ resolve
    //    build/libmuzaiten-audio-verify.so ahead of any installed libexec copy.
    {
        const fs::path buildDir = root / "fake-build";
        const fs::path buildMod = buildDir / kModule;
        const fs::path installDir = root / "fake-installed-libexec";
        const fs::path installMod = installDir / kModule;
        const fs::path testDepth1 = buildDir / "tests" / "test_scan_pipeline";
        const fs::path testDepth2 = buildDir / "tests" / "domain" / "test_domain_source_index";

        writeRegularFile(buildDir / "CMakeCache.txt", "# fake cache\n");
        writeRegularFile(buildDir / "tests" / "CTestTestfile.cmake", "# fake ctest\n");
        writeRegularFile(buildMod, "build-module");
        writeRegularFile(installMod, "installed-module");
        writeExecutable(testDepth1);
        writeExecutable(testDepth2);

        ResolveOptions depth1Opts;
        depth1Opts.selfExecutableOverride = testDepth1;
        depth1Opts.installLibexecDirOverride = installDir;
        check(resolveHelperModule(kModule, depth1Opts) == buildMod.string(),
              "depth-1 build test resolves build-tree module over installed copy");

        ResolveOptions depth2Opts;
        depth2Opts.selfExecutableOverride = testDepth2;
        depth2Opts.installLibexecDirOverride = installDir;
        check(resolveHelperModule(kModule, depth2Opts) == buildMod.string(),
              "depth-2 build test resolves build-tree module over installed copy");
    }

    // 3. Installed bin/muzaiten resolves ../libexec/muzaiten/<module> and NEVER
    //    escapes upward into unmarked parent directories.
    {
        const fs::path prefix = root / "installed-prefix";
        const fs::path selfBin = prefix / "bin" / "muzaiten";
        const fs::path decoyParentMod = prefix / kModule;
        const fs::path libexecMod = prefix / "libexec" / "muzaiten" / kModule;
        writeExecutable(selfBin);
        writeRegularFile(decoyParentMod, "unmarked-parent-decoy");
        writeRegularFile(libexecMod, "installed-libexec-module");

        ResolveOptions opts;
        opts.selfExecutableOverride = selfBin;
        opts.installLibexecDirOverride = root / "nonexistent-install";
        const std::string resolved = resolveHelperModule(kModule, opts);
        check(resolved == libexecMod.string(),
              "installed bin/muzaiten ignores unmarked parent decoy and uses ../libexec/muzaiten/: got=" + resolved);

        // Installed libexec/muzaiten/muzaiten-runtime resolves sibling module in libexec/muzaiten/.
        ResolveOptions fromLibexec;
        fromLibexec.selfExecutableOverride = prefix / "libexec" / "muzaiten" / "muzaiten-runtime";
        fromLibexec.installLibexecDirOverride = root / "nonexistent-install";
        check(resolveHelperModule(kModule, fromLibexec) == libexecMod.string(),
              "installed libexec/muzaiten/muzaiten-runtime resolves sibling module");
    }

    // 4. Explicit env override fails closed without falling back to build tree,
    //    installed libexec, or PATH.
    {
        const fs::path buildDir = root / "env-override-build";
        const fs::path selfBin = buildDir / "muzaiten";
        const fs::path buildMod = buildDir / kModule;
        const fs::path poisonDir = root / "mod-poison-path";
        writeExecutable(selfBin);
        writeRegularFile(buildMod, "real-build-module");
        writeRegularFile(poisonDir / kModule, "poison-path-module");
        pathGuard.set(poisonDir.string() + ":/usr/bin:/bin");

        ResolveOptions opts;
        opts.envVar = "MUZAITEN_AUDIO_VERIFY_MODULE";
        opts.selfExecutableOverride = selfBin;
        opts.installLibexecDirOverride = root / "nonexistent-install";
        opts.allowPathFallback = true; // must be ignored for shared modules

        modEnvGuard.set((root / "nonexistent" / kModule).string());
        check(resolveHelperModule(kModule, opts).empty(),
              "missing MUZAITEN_AUDIO_VERIFY_MODULE fails closed without fallback");

        modEnvGuard.set(std::string(kModule));
        check(resolveHelperModule(kModule, opts).empty(),
              "bare MUZAITEN_AUDIO_VERIFY_MODULE name fails closed without PATH fallback");

        const fs::path customMod = root / "custom-dir" / "custom-verify.so";
        writeRegularFile(customMod, "custom-module");
        modEnvGuard.set(customMod.string());
        check(resolveHelperModule(kModule, opts) == customMod.string(),
              "valid MUZAITEN_AUDIO_VERIFY_MODULE override resolves explicitly");
        modEnvGuard.unset();

        // When no module exists locally or in install dir, PATH is still ignored.
        const fs::path emptySelf = root / "empty-mod-prefix" / "bin" / "muzaiten";
        writeExecutable(emptySelf);
        ResolveOptions noModOpts;
        noModOpts.selfExecutableOverride = emptySelf;
        noModOpts.installLibexecDirOverride = root / "nonexistent-install";
        noModOpts.allowPathFallback = true;
        check(resolveHelperModule(kModule, noModOpts).empty(),
              "resolveHelperModule never searches PATH even when allowPathFallback=true");
    }

    // 5. Directories with the module filename are rejected.
    {
        const fs::path dirTrap = root / "mod-dir-trap";
        const fs::path selfBin = dirTrap / "muzaiten";
        writeExecutable(selfBin);
        fs::create_directories(dirTrap / kModule);

        ResolveOptions opts;
        opts.selfExecutableOverride = selfBin;
        opts.installLibexecDirOverride = root / "nonexistent-install";
        check(resolveHelperModule(kModule, opts).empty(),
              "directory named like helper module is rejected");
    }
}

} // namespace

int main()
{
    const fs::path root = fs::temp_directory_path()
        / ("muzaiten-helper-paths-test-" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);

    testSiblingAndLibexecResolution(root);
    testSignerRejectsPathPoisoning(root);
    testHelperModuleResolution(root);

    fs::remove_all(root, ec);

    if (gFailures > 0) {
        std::cerr << gFailures << " failure(s) in test_helper_paths\n";
        return 1;
    }
    return 0;
}
