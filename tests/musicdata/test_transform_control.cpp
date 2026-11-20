#include "musicdata/DocumentTransform.h"

#include <iostream>

using namespace muzaiten::musicdata;
namespace fs = std::filesystem;

int main(int argc, char **argv)
try {
    static_assert(mztRouteSerializedLimit == 1073741824);
    if (argc != 3)
        return 1;
    const fs::path input(argv[1]), directory(argv[2]);
    const auto limit = fs::file_size(input);
    unsigned reads = 0;
    try {
        (void)readMztForImport(input, {}, [&] { return ++reads > 1; }, limit);
        return 2;
    } catch (const CodecError &error) {
        if (std::string_view(error.what()) != "CANCELLED")
            throw;
    }
    const auto target = directory / "cancelled.mzt";
    TransformOptions options;
    bool sawStage = false;
    options.cancelled = [&] {
        for (const auto &file : fs::directory_iterator(directory)) {
            if (file.path().filename().string().starts_with(".mdm-stage-") && file.file_size() > 0)
                sawStage = true;
        }
        return sawStage;
    };
    try {
        (void)projectSharingDocument(input, target, {}, options);
        return 3;
    } catch (const CodecError &error) {
        if (std::string_view(error.what()) != "CANCELLED")
            throw;
    }
    return sawStage && fs::is_empty(directory) ? 0 : 4;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 5;
}
