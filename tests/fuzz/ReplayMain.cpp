#include "FuzzTarget.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

// Runs the target once for every file under the given paths, so any compiler
// can check the stored inputs without libFuzzer.
int main(int argc, char **argv)
{
    std::vector<std::filesystem::path> inputs;
    for (int at = 1; at < argc; ++at) {
        const std::filesystem::path path(argv[at]);
        if (!std::filesystem::is_directory(path)) {
            inputs.push_back(path);
            continue;
        }
        for (const auto &entry : std::filesystem::recursive_directory_iterator(path))
            if (entry.is_regular_file()) inputs.push_back(entry.path());
    }
    if (inputs.empty()) {
        std::fputs("No stored inputs were found\n", stderr);
        return 1;
    }
    std::ranges::sort(inputs);
    for (const auto &path : inputs) {
        std::ifstream file(path, std::ios::binary);
        const std::vector<char> bytes((std::istreambuf_iterator<char>(file)), {});
        if (file.bad() || !file.is_open()) {
            std::fprintf(stderr, "Cannot read %s\n", path.c_str());
            return 1;
        }
        // Named first, so a crash is reported next to the input that caused it.
        std::printf("%s\n", path.c_str());
        std::fflush(stdout);
        LLVMFuzzerTestOneInput(reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size());
    }
    return 0;
}
