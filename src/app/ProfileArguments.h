#pragma once

#include <array>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <vector>

namespace ProfileArguments {
struct SharedOption {
    std::string_view name;
    const char *environment;
    bool takesValue;
    const char *description;
};

inline constexpr SharedOption sharedOptions[] = {
    {"--state-root", "MUZAITEN_STATE_ROOT", true, "Store data, state, cache and config under one directory."},
    {"--dev-state", "MUZAITEN_DEV_STATE", false, "Use ./dev-state relative to the current directory."},
    {"--data-dir", "MUZAITEN_DATA_DIR", true, "Override the data directory."},
    {"--state-dir", "MUZAITEN_STATE_DIR", true, "Override the state directory."},
    {"--cache-dir", "MUZAITEN_CACHE_DIR", true, "Override the cache directory."},
    {"--config-dir", "MUZAITEN_CONFIG_DIR", true, "Override the config directory."},
};

struct Selection {
    std::vector<bool> consumed;
    std::array<const char *, std::size(sharedOptions)> values{};

    bool parse(int argc, char **argv, bool launcher)
    {
        consumed.resize(argc);
        bool sawCommand = false;
        // `authority resolve` has its own --cache-dir for lookup responses.
        std::string_view command;
        bool ownsCacheDir = false;
        int opaqueOperands = 0;
        for (int i = 1; i < argc; ++i) {
            const std::string_view word(argv[i]);
            if (opaqueOperands && word != "--json") {
                --opaqueOperands;
                continue;
            }
            bool matched = false;
            for (size_t j = 0; j < values.size(); ++j) {
                const auto &option = sharedOptions[j];
                const bool joined = option.takesValue && word.starts_with(option.name)
                    && word.substr(option.name.size()).starts_with('=');
                if (word != option.name && !joined) continue;
                if (ownsCacheDir && option.name == "--cache-dir") break;
                if (values[j]) {
                    std::fprintf(stderr, "muzaiten: %s may be given once\n", option.name.data());
                    return false;
                }
                consumed[i] = true;
                const char *value = "1";
                if (option.takesValue) {
                    value = joined ? argv[i] + option.name.size() + 1 : (++i < argc ? argv[i] : nullptr);
                    if (!value || !*value || (!joined && *value == '-')) {
                        std::fprintf(stderr, "muzaiten: %s requires a directory\n", option.name.data());
                        return false;
                    }
                    consumed[i] = true;
                }
                values[j] = value;
                matched = true;
                break;
            }
            if (launcher && !sawCommand && !matched && word != "--json") {
                if (word == "gui") break;
                sawCommand = true;
                command = word;
                if (word == "play-extension") opaqueOperands = 2;
            } else if (command == "authority" && !matched && word == "resolve") {
                ownsCacheDir = true;
            }
        }
        if (values[0] && values[1]) {
            std::fputs("muzaiten: choose either --state-root or --dev-state\n", stderr);
            return false;
        }
        return true;
    }

    bool apply() const
    {
        for (size_t j = 0; j < values.size(); ++j) {
            if (values[j] && setenv(sharedOptions[j].environment, values[j], 1) < 0) {
                std::perror("muzaiten: select profile");
                return false;
            }
        }
        return true;
    }
};
}
