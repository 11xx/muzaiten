#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "native/EventLoop.h"
#include "native/HttpClient.h"
#include "native/NetworkActivity.h"

#include <set>
#include <string>

using namespace muzaiten::native;

class NetworkActivityTest {
public:
    NT_SUITE(NetworkActivityTest)
        NT_CASE(refusesARequestWithoutAReason)
        NT_CASE(recordsTheHostOnly)
        NT_CASE(leavesLoopbackOut)
        NT_CASE(staysBounded)
        NT_CASE(everyUseHasWordsForTheListener)
    NT_END_SUITE()

    void init() { NetworkActivity::clearForTesting(); }

    void refusesARequestWithoutAReason()
    {
        const auto response = send("https://service.invalid/path", NetworkUse::Unstated);
        NT_VERIFY(response.error.contains("no reason stated"));
        NT_VERIFY(NetworkActivity::contacts().empty());
    }

    void recordsTheHostOnly()
    {
        // The name never resolves. What counts is that the attempt is listed.
        (void)send("https://Service.invalid/listen?token=private", NetworkUse::Scrobble, "song");
        (void)send("https://service.invalid/listen?token=private", NetworkUse::Scrobble, "song");
        const auto contacts = NetworkActivity::contacts();
        NT_COMPARE(contacts.size(), std::size_t{1});
        NT_COMPARE(contacts[0].to, std::string("service.invalid"));
        NT_COMPARE(contacts[0].count, std::uint64_t{2});
        NT_COMPARE(contacts[0].bytesSent, std::uint64_t{8});
        NT_VERIFY(contacts[0].lastAt > 0);
    }

    void leavesLoopbackOut()
    {
        for (const auto *url : {"http://127.0.0.1:1/", "http://[::1]:1/", "http://localhost:1/"}) {
            const auto response = send(url, NetworkUse::Unstated);
            NT_VERIFY2(!response.error.contains("no reason stated"), url);
        }
        NT_VERIFY(NetworkActivity::contacts().empty());
    }

    void staysBounded()
    {
        for (int host = 0; host < 1000; ++host) NetworkActivity::record(NetworkUse::Stream, std::to_string(host) + ".invalid");
        const auto contacts = NetworkActivity::contacts();
        NT_VERIFY(contacts.size() <= 257);
        std::uint64_t total = 0;
        for (const auto &contact : contacts) total += contact.count;
        NT_COMPARE(total, std::uint64_t{1000});
    }

    void everyUseHasWordsForTheListener()
    {
        std::set<std::string_view> ids;
        std::set<NetworkUse> uses;
        for (const auto &use : networkUses()) {
            NT_VERIFY(!use.title.empty() && use.sends.ends_with('.'));
            NT_VERIFY(ids.insert(use.id).second);
            NT_VERIFY(uses.insert(use.use).second);
        }
        NT_VERIFY(!uses.contains(NetworkUse::Unstated));
    }

private:
    static HttpResponse send(const std::string &url, NetworkUse use, std::string_view body = {})
    {
        EventLoop loop;
        HttpClient client(loop);
        HttpRequest request;
        request.method = body.empty() ? "GET" : "POST";
        request.url = url;
        request.use = use;
        request.body.assign(body.begin(), body.end());
        request.bypassProxy = true;
        request.connectTimeout = std::chrono::milliseconds(500);
        request.timeout = std::chrono::milliseconds(1000);
        HttpResponse out;
        client.send(std::move(request), [&](HttpResponse response) {
            out = std::move(response);
            loop.quit();
        });
        loop.run();
        return out;
    }
};

NT_MAIN(NetworkActivityTest)
