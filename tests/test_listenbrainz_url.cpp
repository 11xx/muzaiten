#include "NativeTest.h"
#include "scrobble/ListenBrainzUrl.h"

#include <string>

class ListenBrainzUrlTest final {
public:
    NT_SUITE(ListenBrainzUrlTest)
        NT_CASE(appendsVersionSegmentToServerRoot)
        NT_CASE(absorbsExplicitVersionSegment)
        NT_CASE(preservesPathPrefix)
        NT_CASE(preservesPort)
        NT_CASE(lowercasesHost)
        NT_DATA_CASE(rejectsInvalidBases)
        NT_CASE(buildsEndpointsFromApiRoot)
    NT_END_SUITE()

    void appendsVersionSegmentToServerRoot()
    {
        const auto result = ListenBrainzUrl::normalizeBase("https://koito.example");
        NT_VERIFY(result.valid);
        NT_COMPARE(result.apiRoot, std::string("https://koito.example/1"));

        // Surrounding whitespace and a trailing slash are noise, not meaning.
        NT_COMPARE(ListenBrainzUrl::normalizeBase("  https://koito.example/  ").apiRoot,
                   std::string("https://koito.example/1"));
    }

    void absorbsExplicitVersionSegment()
    {
        // Pointing at the server root and at the API root must land on one root, so
        // that the same server entered either way stays a single destination.
        NT_COMPARE(ListenBrainzUrl::normalizeBase("https://api.listenbrainz.org/1").apiRoot,
                   ListenBrainzUrl::officialApiRoot());
        NT_COMPARE(ListenBrainzUrl::normalizeBase("https://api.listenbrainz.org").apiRoot,
                   ListenBrainzUrl::officialApiRoot());
        NT_COMPARE(ListenBrainzUrl::normalizeBase("https://api.listenbrainz.org/1/").apiRoot,
                   ListenBrainzUrl::officialApiRoot());
    }

    void preservesPathPrefix()
    {
        NT_COMPARE(ListenBrainzUrl::normalizeBase("https://example.test/music").apiRoot,
                   std::string("https://example.test/music/1"));
        NT_COMPARE(ListenBrainzUrl::normalizeBase("https://example.test/music/1").apiRoot,
                   std::string("https://example.test/music/1"));
        NT_COMPARE(ListenBrainzUrl::normalizeBase("https://example.test/a/b/c").apiRoot,
                   std::string("https://example.test/a/b/c/1"));
        // Only a trailing version segment is absorbed; one inside the prefix stays.
        NT_COMPARE(ListenBrainzUrl::normalizeBase("https://example.test/1/koito").apiRoot,
                   std::string("https://example.test/1/koito/1"));
    }

    void preservesPort()
    {
        NT_COMPARE(ListenBrainzUrl::normalizeBase("http://127.0.0.1:4110").apiRoot,
                   std::string("http://127.0.0.1:4110/1"));
        NT_COMPARE(ListenBrainzUrl::normalizeBase("http://127.0.0.1:4110/koito/1").apiRoot,
                   std::string("http://127.0.0.1:4110/koito/1"));
    }

    void lowercasesHost()
    {
        NT_COMPARE(ListenBrainzUrl::normalizeBase("https://Koito.EXAMPLE/Music").apiRoot,
                   std::string("https://koito.example/Music/1"));
    }

    void rejectsInvalidBases_data()
    {
        nt::addRow("empty", std::string{});
        nt::addRow("blank", std::string("   "));
        nt::addRow("no scheme", std::string("koito.example"));
        nt::addRow("ftp scheme", std::string("ftp://koito.example"));
        nt::addRow("file scheme", std::string("file:///tmp/koito"));
        nt::addRow("no host", std::string("https:///1"));
        nt::addRow("credentials", std::string("https://user:pass@koito.example"));
        nt::addRow("user only", std::string("https://user@koito.example"));
        nt::addRow("query", std::string("https://koito.example/1?token=secret"));
        nt::addRow("fragment", std::string("https://koito.example/1#anchor"));
        nt::addRow("dot segment", std::string("https://koito.example/./1"));
        nt::addRow("dotdot segment", std::string("https://koito.example/a/../1"));
    }

    void rejectsInvalidBases()
    {
        const auto &input = nt::fetch<std::string>();

        const auto result = ListenBrainzUrl::normalizeBase(input);
        NT_VERIFY(!result.valid);
        NT_VERIFY(result.apiRoot.empty());
        NT_VERIFY(!result.error.empty());
    }

    void buildsEndpointsFromApiRoot()
    {
        const std::string root = ListenBrainzUrl::normalizeBase("https://example.test/music").apiRoot;
        NT_COMPARE(ListenBrainzUrl::submitListensUrl(root), std::string("https://example.test/music/1/submit-listens"));
        NT_COMPARE(ListenBrainzUrl::validateTokenUrl(root), std::string("https://example.test/music/1/validate-token"));

        NT_COMPARE(ListenBrainzUrl::submitListensUrl(ListenBrainzUrl::officialApiRoot()),
                   std::string("https://api.listenbrainz.org/1/submit-listens"));
        NT_COMPARE(ListenBrainzUrl::validateTokenUrl(ListenBrainzUrl::officialApiRoot()),
                   std::string("https://api.listenbrainz.org/1/validate-token"));
    }
};

NT_MAIN(ListenBrainzUrlTest)
