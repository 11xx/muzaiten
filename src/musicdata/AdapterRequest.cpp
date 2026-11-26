#include "AdapterRequest.h"

#include "TransformRecords.h"
#include "Twin.h"

namespace muzaiten::musicdata {
namespace {

constexpr auto requestLimit = 1ULL << 20;

Value jsonRequest(std::istream &stream, TransformContext &context, std::string_view twinMember)
{
    std::pmr::string json(&context.memory);
    std::array<char, 8192> chunk;
    while (stream) {
        context.checkpoint();
        stream.read(chunk.data(), chunk.size());
        json.append(chunk.data(), static_cast<std::size_t>(stream.gcount()));
    }
    context.checkpoint();
    requireRule(stream.eof(), "FRAME-IO");
    return parseRequestJson(json, &context.memory, twinMember);
}

std::vector<std::string> requestList(const Value *value, const char *rule)
{
    const auto *entries = get<Value::Array>(value);
    requireRule(entries, rule);
    std::vector<std::string> result;
    result.reserve(entries->size());
    for (const auto &entry : *entries) {
        const auto *name = get<std::string>(&entry);
        requireRule(name, rule);
        result.push_back(*name);
    }
    return result;
}

}

Value readAdapterRequest(const char *path, const AdapterOptions &options, std::string_view twinMember)
{
    TransformContext context(options.io);
    TransformInput input(context);
    auto &stream = input.open(path);
    input.restrictTo(requestLimit);
    return jsonRequest(stream, context, twinMember);
}

Value readAdapterRequest(std::istream &input, const AdapterOptions &options, std::string_view twinMember)
{
    TransformContext context(options.io);
    CountedInput bounded(*input.rdbuf(), context.report.serializedBytes, requestLimit, context.options.cancelled);
    std::istream stream(&bounded);
    stream.exceptions(std::ios::badbit);
    return jsonRequest(stream, context, twinMember);
}

HistorySelection readAdapterSelection(const char *path, const AdapterOptions &options)
{
    constexpr auto rule = "ADAPTER-SELECTION";
    const auto body = readAdapterRequest(path, options);
    const auto *map = get<Value::Map>(&body);
    requireRule(map && map->size() == 2 && member(body, "histories"), rule);
    HistorySelection result{requestList(member(body, "listeners"), rule), std::nullopt};
    const auto *histories = member(body, "histories");
    if (text(histories) != "all")
        result.histories = requestList(histories, rule);
    return result;
}

SharingOptions readAdapterPolicy(const char *path, const AdapterOptions &options)
{
    constexpr auto rule = "ADAPTER-SHARING-POLICY";
    const auto body = readAdapterRequest(path, options);
    const auto *map = get<Value::Map>(&body);
    requireRule(map && map->size() <= 1, rule);
    SharingOptions sharing;
    if (map->empty())
        return sharing;
    for (const auto &item : requestList(member(body, "included"), rule)) {
        bool *admit = nullptr;
        if (item == "personal")
            admit = &sharing.includePersonal;
        else if (item == "unclassified")
            admit = &sharing.includeUnclassified;
        else if (item == "public")
            admit = &sharing.includePublic;
        requireRule(admit && !*admit, rule);
        *admit = true;
    }
    return sharing;
}

}
