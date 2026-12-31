#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "scanner/DirectoryWalker.h"

#include <algorithm>
#include <string>
#include <vector>

using namespace std::string_literals;

class AppleDoubleFilesTest final {
public:
    NT_SUITE(AppleDoubleFilesTest)
        NT_CASE(skipsTheCompanionFilesOfMacOs)
    NT_END_SUITE()

    void skipsTheCompanionFilesOfMacOs()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.writeFile("Amber.mp3", "song"));
        NT_VERIFY(dir.writeFile("._Amber.mp3", "\0\x05\x16\x07\0\x02\0\0Mac OS X"s));
        // The name alone does not make a companion file.
        NT_VERIFY(dir.writeFile("._Quill.mp3", "song"));

        std::vector<std::string> names;
        for (const auto &found : DirectoryWalker({.threads = 1}).enumerate(dir.path()))
            names.push_back(found.path.substr(found.path.rfind('/') + 1));
        std::ranges::sort(names);
        NT_COMPARE(names, (std::vector<std::string>{"._Quill.mp3", "Amber.mp3"}));
    }
};

NT_MAIN(AppleDoubleFilesTest)
