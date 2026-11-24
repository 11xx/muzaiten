#include "scrobble/LastFmCredentials.h"

#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>

// Safe caller check for embedded Last.fm build credential state.
// Never prints credential values; reports only enabled/disabled and pass/fail.
int main(int argc, char *argv[]) {
    std::string_view mode;
    if (argc == 2) {
        mode = argv[1];
    } else if (argc > 2) {
        std::cerr << "usage: test_lastfm_build_credentials [--expect-disabled|--expect-configured]\n";
        return 2;
    }

    const bool hasDefaults = LastFmCredentials::hasEmbeddedDefaults();
    const std::string apiKey = LastFmCredentials::defaultApiKey();
    const std::string sharedSecret = LastFmCredentials::defaultSharedSecret();

    if (apiKey.empty() != sharedSecret.empty()) {
        std::cerr << "lastfm-build-credentials: inconsistent partial defaults\n";
        return 1;
    }
    if (hasDefaults != (!apiKey.empty() && !sharedSecret.empty())) {
        std::cerr << "lastfm-build-credentials: hasEmbeddedDefaults mismatch\n";
        return 1;
    }

    if (mode == "--expect-disabled") {
        if (hasDefaults || !apiKey.empty() || !sharedSecret.empty()) {
            std::cerr << "lastfm-build-credentials: expected disabled, got enabled\n";
            return 1;
        }
        std::cout << "lastfm-build-credentials: disabled\n";
        return 0;
    }

    if (mode == "--expect-configured") {
        if (!hasDefaults || apiKey.empty() || sharedSecret.empty()) {
            std::cerr << "lastfm-build-credentials: expected enabled, got disabled\n";
            return 1;
        }
        const char *expectedKey = std::getenv("MUZAITEN_CHECK_API_KEY");
        const char *expectedSecret = std::getenv("MUZAITEN_CHECK_SHARED_SECRET");
        if (expectedKey != nullptr || expectedSecret != nullptr) {
            if (expectedKey == nullptr || expectedSecret == nullptr) {
                std::cerr << "lastfm-build-credentials: incomplete expected comparison env\n";
                return 2;
            }
            const bool matched = (apiKey == expectedKey) && (sharedSecret == expectedSecret);
            if (!matched) {
                std::cerr << "lastfm-build-credentials: enabled match=fail\n";
                return 1;
            }
            std::cout << "lastfm-build-credentials: enabled match=pass\n";
            return 0;
        }
        std::cout << "lastfm-build-credentials: enabled\n";
        return 0;
    }

    if (!mode.empty()) {
        std::cerr << "lastfm-build-credentials: unknown option\n";
        return 2;
    }

    std::cout << "lastfm-build-credentials: " << (hasDefaults ? "enabled" : "disabled") << "\n";
    return 0;
}
