#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "scanner/DirectoryWalker.h"

#include <algorithm>
#include <string>
#include <vector>

class DirectoryWalkerTest final {
public:
    NT_SUITE(DirectoryWalkerTest)
        NT_CASE(skipsTheCopyOfARatingBeingSaved)
    NT_END_SUITE()

    void skipsTheCopyOfARatingBeingSaved()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.writeFile("song.flac", "song"));
        NT_VERIFY(dir.writeFile(".hidden song.flac", "song"));
        NT_VERIFY(dir.writeFile(".muzaiten-tag-Ab12Cd.flac", "copy"));

        std::vector<std::string> names;
        for (const auto &found : DirectoryWalker({}).enumerate(dir.pathString()))
            names.push_back(found.path.substr(dir.pathString().size() + 1));
        std::ranges::sort(names);

        NT_COMPARE(names, (std::vector<std::string>{".hidden song.flac", "song.flac"}));
    }
};

NT_MAIN(DirectoryWalkerTest)
