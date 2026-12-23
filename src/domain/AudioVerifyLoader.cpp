#include "domain/AudioVerifyLoader.h"

#include "core/HelperPaths.h"
#include "domain/AudioVerifyModuleAbi.h"
#include "native/Log.h"

#include <array>
#include <atomic>
#include <cstdlib>
#include <dlfcn.h>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace muzaiten::domain {
namespace {

struct LoadedModule {
    void *handle = nullptr;
    MztAudioVerifyProbeFdFn probeFn = nullptr;
};

struct LoaderState {
    std::mutex mutex;
    std::atomic<MztAudioVerifyProbeFdFn> defaultProbeFn{nullptr};
    bool defaultLoadFailed = false;
    std::string defaultError;
    // Loaded handles are retained for process lifetime because FFmpeg registers
    // global codec and runtime state that is unsafe to dlclose while in use.
    std::unordered_map<std::string, LoadedModule> loadedByPath;
};

LoaderState &loaderState()
{
    static LoaderState state;
    return state;
}

MztAudioVerifyProbeFdFn loadModuleLocked(
    LoaderState &state,
    const std::string &modulePath,
    std::string &errorOut)
{
    if (const auto it = state.loadedByPath.find(modulePath); it != state.loadedByPath.end()) {
        return it->second.probeFn;
    }

    (void)::dlerror();
    void *handle = ::dlopen(modulePath.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        const char *dlErr = ::dlerror();
        errorOut = "Failed to load audio verification module '" + modulePath + "': "
            + (dlErr ? std::string(dlErr) : std::string("unknown dlopen error"));
        return nullptr;
    }

    (void)::dlerror();
    void *rawAbi = ::dlsym(handle, MZT_AUDIO_VERIFY_ABI_VERSION_SYMBOL);
    const char *abiErr = ::dlerror();
    if (!rawAbi || abiErr != nullptr) {
        errorOut = "Audio verification module '" + modulePath + "' is missing symbol '"
            + MZT_AUDIO_VERIFY_ABI_VERSION_SYMBOL + "'";
        if (abiErr != nullptr) {
            errorOut += ": ";
            errorOut += abiErr;
        }
        ::dlclose(handle);
        return nullptr;
    }

    const auto abiFn = reinterpret_cast<MztAudioVerifyAbiVersionFn>(rawAbi);
    const uint32_t moduleAbi = abiFn();
    if (moduleAbi != MZT_AUDIO_VERIFY_ABI_VERSION) {
        errorOut = "Audio verification module '" + modulePath + "' ABI version mismatch: expected "
            + std::to_string(MZT_AUDIO_VERIFY_ABI_VERSION) + ", got " + std::to_string(moduleAbi);
        ::dlclose(handle);
        return nullptr;
    }

    (void)::dlerror();
    void *rawProbe = ::dlsym(handle, MZT_AUDIO_VERIFY_PROBE_SYMBOL);
    const char *probeErr = ::dlerror();
    if (!rawProbe || probeErr != nullptr) {
        errorOut = "Audio verification module '" + modulePath + "' is missing symbol '"
            + MZT_AUDIO_VERIFY_PROBE_SYMBOL + "'";
        if (probeErr != nullptr) {
            errorOut += ": ";
            errorOut += probeErr;
        }
        ::dlclose(handle);
        return nullptr;
    }

    const auto probeFn = reinterpret_cast<MztAudioVerifyProbeFdFn>(rawProbe);
    state.loadedByPath.emplace(modulePath, LoadedModule{handle, probeFn});
    return probeFn;
}

MztAudioVerifyProbeFdFn resolveAndLoadModule(std::string &errorOut)
{
    LoaderState &state = loaderState();

    const char *envOverride = std::getenv(MZT_AUDIO_VERIFY_ENV_VAR);
    if (envOverride != nullptr && envOverride[0] != '\0') {
        const std::string_view envView(envOverride);
        helper_paths::ResolveOptions opts;
        opts.envVar = MZT_AUDIO_VERIFY_ENV_VAR;
        const std::string modulePath = helper_paths::resolveHelperModule(MZT_AUDIO_VERIFY_MODULE_FILENAME, opts);
        if (modulePath.empty()) {
            if (envView.find('/') == std::string_view::npos) {
                errorOut = std::string("Invalid ") + MZT_AUDIO_VERIFY_ENV_VAR
                    + " value '" + std::string(envView) + "': path must include a directory separator";
            } else {
                errorOut = std::string("Audio verification module not found or unreadable at ")
                    + MZT_AUDIO_VERIFY_ENV_VAR + "='" + std::string(envView) + "'";
            }
            return nullptr;
        }
        std::lock_guard<std::mutex> lock(state.mutex);
        return loadModuleLocked(state, modulePath, errorOut);
    }

    if (MztAudioVerifyProbeFdFn cached = state.defaultProbeFn.load(std::memory_order_acquire)) {
        return cached;
    }

    std::lock_guard<std::mutex> lock(state.mutex);
    if (MztAudioVerifyProbeFdFn cached = state.defaultProbeFn.load(std::memory_order_relaxed)) {
        return cached;
    }
    if (state.defaultLoadFailed) {
        errorOut = state.defaultError;
        return nullptr;
    }

    const std::string modulePath = helper_paths::resolveHelperModule(MZT_AUDIO_VERIFY_MODULE_FILENAME);
    if (modulePath.empty()) {
        state.defaultError = std::string("Audio verification module '") + MZT_AUDIO_VERIFY_MODULE_FILENAME
            + "' not found in build tree or libexec directory (set " + MZT_AUDIO_VERIFY_ENV_VAR + " to override)";
        state.defaultLoadFailed = true;
        errorOut = state.defaultError;
        native::logWarn("muzaiten.audio.verify", state.defaultError);
        return nullptr;
    }

    std::string loadErr;
    MztAudioVerifyProbeFdFn probeFn = loadModuleLocked(state, modulePath, loadErr);
    if (!probeFn) {
        state.defaultError = std::move(loadErr);
        state.defaultLoadFailed = true;
        errorOut = state.defaultError;
        native::logWarn("muzaiten.audio.verify", state.defaultError);
        return nullptr;
    }

    state.defaultProbeFn.store(probeFn, std::memory_order_release);
    return probeFn;
}

} // namespace

bool verifyAudioModuleAvailable(std::string *errorOut)
{
    std::string err;
    const MztAudioVerifyProbeFdFn fn = resolveAndLoadModule(err);
    if (fn != nullptr) {
        if (errorOut)
            errorOut->clear();
        return true;
    }
    if (errorOut)
        *errorOut = std::move(err);
    return false;
}

AudioVerifyProbeOutcome probeAudioFdWithModule(
    int fd,
    const char *filenameHint,
    std::uint64_t maxBytesRead,
    int maxAudioPackets)
{
    AudioVerifyProbeOutcome outcome;
    std::string loadErr;
    const MztAudioVerifyProbeFdFn probeFn = resolveAndLoadModule(loadErr);
    if (!probeFn) {
        outcome.result = RatingPublicationProof::AudioFrameProbeResult::Inconclusive;
        outcome.moduleUnavailable = true;
        outcome.error = std::move(loadErr);
        return outcome;
    }

    MztAudioVerifyRequest req{};
    req.abi_version = MZT_AUDIO_VERIFY_ABI_VERSION;
    req.fd = fd;
    req.filename_hint = filenameHint;
    req.max_bytes_read = maxBytesRead;
    req.max_audio_packets = maxAudioPackets;

    std::array<char, 256> errBuf{};
    const MztAudioVerifyResult rc = probeFn(&req, errBuf.data(), errBuf.size());
    errBuf.back() = '\0';
    outcome.error = errBuf.data();

    switch (rc) {
    case MZT_AUDIO_DECODABLE:
        outcome.result = RatingPublicationProof::AudioFrameProbeResult::Decodable;
        break;
    case MZT_AUDIO_UNDECODABLE:
        outcome.result = RatingPublicationProof::AudioFrameProbeResult::NoDecodableAudio;
        break;
    case MZT_AUDIO_INCONCLUSIVE:
    default:
        outcome.result = RatingPublicationProof::AudioFrameProbeResult::Inconclusive;
        break;
    }
    return outcome;
}

} // namespace muzaiten::domain
