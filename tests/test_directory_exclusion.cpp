#include "NativeTest.h"
#include "scanner/DirectoryExclusion.h"

#include <string>
#include <vector>

using muzaiten::scanner::DirectoryExclusionMatcher;

class DirectoryExclusionTest final {
public:
    NT_SUITE(DirectoryExclusionTest)
        NT_CASE(questionMarkMatchesOneCharacter)
    NT_END_SUITE()

    void questionMarkMatchesOneCharacter()
    {
        const auto hides = [](const std::string &pattern, const std::string &folder) {
            return DirectoryExclusionMatcher(std::vector<std::string>{pattern})
                .matchesPathUnderRoot(folder, /*isFile=*/false);
        };
        NT_VERIFY(hides("Caf?", "Cafe"));
        NT_VERIFY(hides("Caf?", "Café"));
        NT_VERIFY(hides("第?巻", "第二巻"));
        NT_VERIFY(hides("*?巻", "全第二巻"));
        NT_VERIFY(hides("live/?bend", "live/Äbend"));

        NT_VERIFY(!hides("Caf??", "Café"));
        NT_VERIFY(!hides("live?old", "live/old"));
    }
};

NT_MAIN(DirectoryExclusionTest)
