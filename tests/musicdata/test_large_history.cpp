#include "musicdata/PortableInput.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#include <iostream>
#include <unistd.h>

using namespace muzaiten::musicdata;
namespace fs = std::filesystem;

namespace {

// About eleven years with a hundred listens a day.
constexpr std::uint64_t listens = 400000, songs = 1000;

std::string identity(std::string_view prefix, std::uint64_t number)
{
    TypeId id{std::string(prefix), {}};
    for (unsigned i = 0; i < 8; ++i)
        id.uuid[15 - i] = static_cast<std::uint8_t>(number >> (8 * i));
    return id.format();
}

Value names(std::string_view prefix)
{
    Value::Array result;
    result.push_back(stringValue(identity(prefix, 1)));
    return {std::move(result)};
}

Value scope()
{
    auto result = object();
    setMember(result, "listeners", names("listener"));
    setMember(result, "histories", names("history"));
    return result;
}

Value header()
{
    auto coverage = object();
    setMember(coverage, "current_state", stringValue("complete"));
    setMember(coverage, "causal_history", stringValue("complete"));
    auto body = object();
    setMember(body, "format", stringValue("mhm"));
    setMember(body, "version", Value{std::uint64_t{1}});
    setMember(body, "draft", Value{std::uint64_t{6}});
    setMember(body, "profile", stringValue("private"));
    setMember(body, "generation", stringValue(identity("generation", 1)));
    setMember(body, "selection", scope());
    setMember(body, "inventory", scope());
    setMember(body, "coverage", std::move(coverage));
    return body;
}

Value listen(std::uint64_t number)
{
    auto at = object();
    setMember(at, "utc", Value{std::uint64_t{1500000000000} + number * 1000});
    setMember(at, "precision", stringValue("millisecond"));
    setMember(at, "anchor", stringValue("start"));
    auto display = object();
    setMember(display, "title", stringValue("Invented song " + std::to_string(number % songs)));
    setMember(display, "artist", stringValue("Invented artist"));
    auto body = object();
    setMember(body, "id", stringValue(identity("listen", number)));
    setMember(body, "history", stringValue(identity("history", 1)));
    setMember(body, "origin", stringValue(identity("origin", 1)));
    setMember(body, "witness", stringValue("native-player"));
    setMember(body, "recording", stringValue(identity("recording", number % songs + 1)));
    setMember(body, "at", std::move(at));
    setMember(body, "display", std::move(display));
    return body;
}

struct Listens final : RecordVisitor {
    void record(Carrier, RecordKind kind, const Value &, ByteView) override { count += kind == RecordKind::Listen; }
    void finish(const Digest &) override {}
    std::uint64_t count = 0;
};

}

int main()
{
    auto pattern = (fs::temp_directory_path() / "mdm-history-XXXXXX").string();
    if (!::mkdtemp(pattern.data()))
        return 1;
    const fs::path directory(pattern);
    struct Cleanup {
        const fs::path &path;
        ~Cleanup() { std::error_code ignored; fs::remove_all(path, ignored); }
    } cleanup{directory};
    const auto file = directory / "history.mhm";
    std::string_view step = "export";
    try {
        {
            TransformContext context({});
            TransformRecords records(&context.memory);
            for (std::uint64_t i = 1; i <= songs; ++i) {
                auto body = object();
                setMember(body, "id", stringValue(identity("recording", i)));
                records.emplace_back(RecordKind::Recording, encodeNamed(RecordKind::Recording, body), &context.memory);
            }
            auto history = object();
            setMember(history, "id", stringValue(identity("history", 1)));
            setMember(history, "listener", stringValue(identity("listener", 1)));
            setMember(history, "kind", stringValue("native"));
            records.emplace_back(RecordKind::History, encodeNamed(RecordKind::History, history), &context.memory);
            for (std::uint64_t i = 1; i <= listens; ++i) {
                auto body = listen(i);
                records.emplace_back(RecordKind::Listen, encodeNamed(RecordKind::Listen, body), &context.memory);
            }
            auto top = header();
            writeCheckedDocument(Carrier::Mhm, top, records, file, context, false);
        }
        step = "import";
        Listens read;
        if (readPortableInput(file, {}, read).carrier != Carrier::Mhm || read.count != listens)
            return 2;
    } catch (const std::exception &error) {
        std::cerr << step << ": " << error.what() << '\n';
        return 3;
    }
    return 0;
}
