#include "domain/CoreStore.h"

#include "musicdata/Twin.h"
#include "musicdata/TypeId.h"

#include <QCoreApplication>

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <unistd.h>

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;

namespace {

template<class T>
T take(CoreResult<T> result)
{
    if (!result) throw result.error();
    return std::move(*result);
}

void print(const std::optional<Holding> &holding)
{
    if (!holding) {
        std::cout << "missing\n";
        return;
    }
    std::cout << holding->kind << ' ' << holding->release.value_or("-") << ' '
              << dumpTwinRecord(holding->body);
}

void installation(const CoreInstallation &value)
{
    std::cout << value.localGeneration << ' ' << value.listener << ' ' << value.writerOrigin
              << ' ' << value.frontier << std::endl;
}

class BatchInput {
public:
    void add(std::string line)
    {
        line += '\n';
        auto decoded = decodeRecord(buildTwinRecord(line));
        const auto &named = std::get<Value::Map>(decoded.data);
        if (named.size() != 1) throw std::runtime_error("Expected one named record");
        const auto &[name, body] = named.front();
        kinds.push_back(recordKind(asText(name)));
        bodies.push_back(encodeRecord(body));
    }

    std::vector<CatalogueRecord> records() const
    {
        std::vector<CatalogueRecord> refs;
        for (std::size_t n = 0; n < bodies.size(); ++n)
            refs.push_back({kinds[n], bodies[n]});
        return refs;
    }

private:
    std::vector<RecordKind> kinds;
    std::vector<Bytes> bodies;
};

CatalogueSource fixtureSource(const std::string &origin, const std::string &generation, const std::string &playlist)
{
    return {qEnvironmentVariableIsSet("I47_MZT") ? Carrier::Mzt : Carrier::Mlb,
        origin, generation, playlist,
        qEnvironmentVariableIsSet("I47_CORE_PROFILE") ? ValueProfile::Core : ValueProfile::Muzaiten};
}

std::string benchmarkId(std::int64_t n)
{
    return TypeId::mint("recording", n, {}).format();
}

void benchmarkSeed(CoreStore &store, int count)
{
    const auto start = std::chrono::steady_clock::now();
    for (int begin = 1; begin <= count; begin += 2000) {
        BatchInput batch;
        for (int n = begin; n <= count && n < begin + 2000; ++n) {
            batch.add("{\"recording\":{\"id\":\"" + benchmarkId(n) + "\",\"title\":\"Synthetic edition\","
                "\"extensions\":{\"example.benchmark\":{\"$tag\":[60000,\"" + std::string(512, 'a') + "\"]}}}}");
        }
        const auto records = batch.records();
        take(store.accept({{Carrier::Mlb, {}, {}, {}}, records}));
    }
    std::cout << "import_us " << std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - start).count() << '\n';
}

int run(int argc, char **argv)
{
    if (argc == 2 && std::string_view(argv[1]) == "mint") {
        std::cout << GenerationId::mint().text() << '\n';
        return 0;
    }
    if (argc < 4) throw std::runtime_error("Expected root, generation and test operation");
    qputenv("MUZAITEN_STATE_ROOT", argv[1]);
    const auto path = take(CorePath::checked(AppPaths::resolveProfile(), take(GenerationId::parse(argv[2])),
        qEnvironmentVariable("I47_EXPLICIT")));
    const std::string_view operation(argv[3]);
    if (operation == "check") return 0;
    const auto start = std::chrono::steady_clock::now();
    const auto mode = operation == "init" || operation == "bench-seed" ? CoreOpen::Initialize
        : operation.starts_with("put") || operation == "writer" ? CoreOpen::WriteExisting : CoreOpen::ReadSnapshot;
    auto store = take(CoreStore::open(path, mode));
    if (operation == "init" || operation == "meta" || operation == "writer") {
        installation(take(store.installation()));
    } else if (operation == "unopened") {
        auto moved = std::move(store);
        take(store.installation());
    } else if (operation == "readonly-put") {
        take(store.accept({{Carrier::Mlb, {}, {}, {}}, {}}));
    } else if (operation == "get") {
        print(take(store.find(argv[4])));
    } else if (operation == "snapshot") {
        installation(take(store.installation()));
        std::string command;
        std::getline(std::cin, command);
        print(take(store.find(argv[4])));
        installation(take(store.installation()));
    } else if (operation == "trust") {
        std::cout << (take(store.hasOwnOriginTrust(argv[4])) ? "own" : "none") << '\n';
    } else if (operation == "evidence") {
        for (const auto &value : take(store.evidenceFor(argv[4], argv[5], 1000))) print(value);
    } else if (operation == "ext") {
        for (const auto &value : take(store.extensionsAbout(argv[4], 1000))) print(value);
    } else if (operation == "bench-seed") {
        benchmarkSeed(store, std::stoi(argv[4]));
    } else if (operation == "bench-read") {
        const auto opened = std::chrono::steady_clock::now();
        const auto target = benchmarkId(std::stoll(argv[4]));
        const auto holding = take(store.find(target));
        const auto done = std::chrono::steady_clock::now();
        if (!holding || holding->id != target) throw std::runtime_error("Indexed holding missing");
        const auto micros = [](auto interval) {
            return std::chrono::duration_cast<std::chrono::microseconds>(interval).count();
        };
        std::cout << "reopen_us " << micros(opened - start) << " lookup_us " << micros(done - opened)
                  << " rows 1 body_bytes " << holding->body.size() << '\n';
    } else if (operation.starts_with("put")) {
        const auto origin = qgetenv("I47_ORIGIN").toStdString();
        const auto generation = qgetenv("I47_GENERATION").toStdString();
        const auto playlist = qgetenv("I47_PLAYLIST").toStdString();
        BatchInput input;
        for (std::string line; std::getline(std::cin, line);) input.add(std::move(line));
        const auto records = input.records();
        std::size_t checkpoints = 0;
        const auto cancelled = [&] {
            ++checkpoints;
            if (operation == "put-stall" && checkpoints > records.size()) {
                std::cout << "uncommitted" << std::endl;
                for (;;) ::pause();
            }
            return operation == "put-cancel" && checkpoints > records.size();
        };
        const auto committed = take(store.accept({fixtureSource(origin, generation, playlist), records}, cancelled));
        std::cout << "committed " << committed.frontier << ' ' << committed.changed << '\n';
    } else {
        throw std::runtime_error("Unknown test operation");
    }
    return 0;
}

}

int main(int argc, char **argv)
{
    QCoreApplication application(argc, argv);
    try {
        return run(argc, argv);
    } catch (const CoreError &error) {
        constexpr const char *names[]{"unopened", "unsafe", "busy", "wrong-application", "unknown-schema",
            "rejected", "cancelled", "storage"};
        std::cerr << names[static_cast<unsigned>(error.code)] << ' ' << error.detail << '\n';
    } catch (const std::exception &error) {
        std::cerr << "fixture " << error.what() << '\n';
    }
    return 1;
}
