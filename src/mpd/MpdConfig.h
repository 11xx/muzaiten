#pragma once

#include <string>
#include <string_view>
#include <vector>

struct MpdConfig {
    std::string path;
    std::string musicDirectory;
    std::string playlistDirectory;
    std::string dbFile;
    std::string stickerFile;
    std::string metadataToUse;
};

class MpdConfigParser final {
public:
    static MpdConfig parseText(std::string_view text, std::string_view path = {});
    static MpdConfig parseFile(std::string_view path, std::string *error = nullptr);
    static std::vector<std::string> defaultConfigCandidates();

private:
    static bool parseLine(std::string_view line, std::string *key, std::string *value);
};
