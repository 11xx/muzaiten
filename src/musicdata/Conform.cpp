#include "AdapterCommand.h"
#include "DocumentReader.h"
#include "TypeId.h"
#include "TransformCommand.h"

#include <charconv>
#include <iostream>

namespace {

using namespace muzaiten::musicdata;

constexpr int invalid = 1;
constexpr int invocationError = 2;
constexpr int resourceRefusal = 3;

std::size_t budget(std::string_view text)
{
    std::size_t value;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.end())
        throw std::invalid_argument("Expected an unsigned byte budget");
    return value;
}

RevisionIdentity revision(std::string_view text)
{
    if (text.size() == 64 && text.find_first_not_of("0123456789abcdef") == text.npos) {
        std::array<std::uint8_t, 32> digest;
        for (std::size_t i = 0; i < digest.size(); ++i)
            std::from_chars(text.data() + 2 * i, text.data() + 2 * i + 2, digest[i], 16);
        return digest;
    }
    try {
        if (TypeId::parse(text).prefix == "revision")
            return std::string(text);
    } catch (const CodecError &) {
    }
    throw std::invalid_argument("Expected a revision TypeID or lowercase SHA-256");
}

std::string_view carrierName(Carrier carrier)
{
    switch (carrier) {
    case Carrier::Mzt: return "mzt";
    case Carrier::Mhm: return "mhm";
    case Carrier::Mlb: return "mlb";
    }
    return {};
}

void hexDigest(std::ostream &stream, const std::array<std::uint8_t, 32> &digest)
{
    constexpr std::string_view hex = "0123456789abcdef";
    for (const auto byte : digest)
        stream << hex[byte >> 4] << hex[byte & 15];
}

int run(int argc, char **argv)
{
    std::vector<std::filesystem::path> baseFiles;
    std::string_view path;
    ReaderOptions options;
    for (int at = 1; at < argc; ++at) {
        const std::string_view arg(argv[at]);
        const auto value = [&] {
            if (++at == argc)
                throw std::invalid_argument("Missing option value");
            return std::string_view(argv[at]);
        };
        if (arg == "--base")
            baseFiles.emplace_back(value());
        else if (arg == "--profile") {
            const auto profile = value();
            if (profile == "muzaiten")
                options.structure.profile = ValueProfile::Muzaiten;
            else if (profile == "core")
                options.structure.profile = ValueProfile::Core;
            else
                throw std::invalid_argument("Expected core or muzaiten profile");
        } else if (arg == "--budget-bytes")
            options.structure.decodedBudget = budget(value());
        else if (arg == "--retained-bytes")
            options.retainedBudget = budget(value());
        else if (arg == "--value-bytes")
            options.structure.recordValueBudget = budget(value());
        else if (arg == "--current-revision")
            options.currentRevision = revision(value());
        else if (!arg.starts_with('-') && path.empty())
            path = arg;
        else
            throw std::invalid_argument("Unexpected argument");
    }
    if (path.empty())
        throw std::invalid_argument("Expected an input file");
    const auto result = readDocumentFile(path, options, baseFiles);
    std::cout << "{\"format\":\"" << carrierName(result.carrier) << "\",\"diagnostics\":[";
    const char *separator = "";
    // All three strings come from closed rule names and canonical TypeIDs.
    for (const auto &row : result.diagnostics) {
        std::cout << separator << "{\"rule\":\"" << row.rule << "\",\"id\":\"" << row.id
                  << "\",\"parent\":\"" << row.parent << "\"}";
        separator = ",";
    }
    std::cout << "]}\n";
    return std::cout ? 0 : invocationError;
}

}

int main(int argc, char **argv)
try {
    if (const auto adapter = runAdapterCommand(argc, argv))
        return *adapter;
    if (const auto transform = runTransformCommand(argc, argv))
        return *transform;
    return run(argc, argv);
} catch (const BundleChainError &error) {
    std::cerr << "{\"rule\":\"MLB-CHAIN\",\"cause\":\"" << error.cause << "\",\"recovery_point\":";
    if (const auto &point = error.recoveryPoint) {
        std::cerr << "{\"generation\":\"" << point->generation << "\",\"sha256\":\"";
        hexDigest(std::cerr, point->digest);
        std::cerr << "\"}";
    } else {
        std::cerr << "null";
    }
    std::cerr << "}\n";
    return invalid;
} catch (const CodecError &error) {
    const std::string_view rule(error.what());
    std::cerr << rule << '\n';
    if (rule == "RESOURCE-REFUSED")
        return resourceRefusal;
    if (rule == "CANCELLED")
        return 4;
    return rule == "FRAME-IO" || rule == "TRANSFORM-IO" || rule == "ADAPTER-IO" || rule == "OUTPUT-EXISTS"
        || rule == "WRITE-RESPONSE-LOST"
        ? invocationError : invalid;
} catch (const std::bad_alloc &) {
    std::cerr << "RESOURCE-REFUSED\n";
    return resourceRefusal;
} catch (const std::invalid_argument &error) {
    std::cerr << error.what() << '\n';
    return invocationError;
}
